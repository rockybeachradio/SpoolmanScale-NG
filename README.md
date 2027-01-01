# FORK INFO
**SpoolmanScale NG** – a streamlined, KIS-focused UI fork of SpoolmanScale where both the **Slim** and original **Detail** layouts live side by side.<br>
Details about everything added or improved can be found below and in the release notes.<br>
<br>

The maintainer has tested **SpoolmanScale NG** with **FilaMan** as the backend and the **NG** layout.<br>
<br>

**Works without a display:** thanks to the new **Scale** tab in the WebUI, the scale can be operated completely from a web browser – a display is optional. The **Scale** tab mirrors the display's main screen (live weight, Tare, Save, spool details, link / create / copy spools), and everything else is in **Settings**, including guided calibration (**Settings › Spools & scale › Calibration**), tare, backend setup, updates, and backup & restore.<br>
<br>

Upstream mirror branch: `upstream` – tracks `Niko11111/SpoolmanScale` (`main`) 1:1 so new upstream releases can be merged cleanly into `main`.<br>
<br>

# Installation

- **First install / switching from the original:** open the dedicated [web flasher](https://rockybeachradio.github.io/SpoolmanScale-NG/) in Chrome/Edge and flash the scale over USB (do *not* erase memory, so your WiFi, backend and scale settings are kept). Alternatively, upload `SpoolmanScale.bin` from the [Releases](https://github.com/rockybeachradio/SpoolmanScale-NG/releases) page in the scale's web interface.
- **Afterwards:** **Settings › System › Firmware Update** opens the GitHub update screen, which looks for the latest NG version by itself.

[![Latest NG release](https://img.shields.io/github/v/release/rockybeachradio/SpoolmanScale-NG?style=for-the-badge&color=28d49a&label=NG%20release)](https://github.com/rockybeachradio/SpoolmanScale-NG/releases/latest)

# What's new?

- **WebUI overview** – the scale can be used entirely from a web browser, without a display. The browser offers guided scale calibration, available in the expandable **Calibration** section under **Settings › Spools & scale**, and the same settings as the display, including automatic and scheduled update checks and adjustable background intervals. **Settings › Backup & Restore** saves and restores the settings as a JSON file. On the **Scale** tab, **Link by Spool ID** and **Copy by Spool ID** first load the selected spool and show a preview card in its filament colour; nothing is linked or copied until you confirm, and **Back** returns to the ID input. When saving a weight, the display and the WebUI offer two side-by-side buttons, **Save without bag** and **Weighed in the bag**, each showing the resulting weight in grams; the WebUI subtracts the bag weight only when **Weighed in the bag** is chosen. In **Settings › Themes**, **Themes** and **Your own colours** can each be expanded or collapsed. The display shows a confirmation before linking or copying by ID as well. Copying active or archived spools is organised by manufacturer, filament and spool.

- **Spool previews, clearer spool details & backend request overview** *(ng.27)* – **Link by Spool ID** and **Copy by Spool ID** show the selected spool before anything is changed, and **Back** returns to the ID input. **New / Copy** stays available for unknown tags and spools without a tag. More Info explains the **Empty spool weight**, and **Backend requests (last 10 min)** is shown in the WebUI under **Settings › Logs** and on the display under **Settings › System › Diagnostics**. The **Backend** card in **Settings › Status** (formerly **Inventory**) and the Backend row on the display show whether the request limit is OK or reached.
- **User actions never throttled, fixed linking and Back, adjustable background intervals** *(ng.26)* – requests started by placing a spool or by using the display or the WebUI are no longer held back by the background request limits. A background request that is postponed is retried later and no longer shows "server not reachable". **Link by Spool ID** on the display links the tag and then shows the spool. **Back** in **Copy active spool** and **Copy archived spool** returns from the manufacturer list to the New / Copy menu. The intervals of the health check, the FilaMan heartbeat and the AMS status check can be set on the display and in the WebUI.
- **Filament catalogue, clearer linking and copying & central backend requests** *(ng.25)* – **New from Filament** lists the filaments and manufacturers stored in FilaMan or Spoolman, including filaments that have no spool yet. **Link by Spool ID** links the present tag to an existing spool, while **Copy by Spool ID** creates a new one. Copying active or archived spools now goes through manufacturer, filament and spool. Archiving asks in one dialog whether to release the tag. All HTTP requests pass through one central client, and **Backend requests (last 10 min)** lists recent backend requests (since ng.27 in the WebUI under **Settings › Logs**, and on the display in Diagnostics).
- **Backend request limits, automatic Scale cards & update check options** *(ng.24)* – the scale caches lists from the backend, including empty and failed answers, limits how often it asks the backend, and postpones network requests when memory is low. This fixes a freeze that occurred when an unknown NFC tag stayed on the scale with FilaMan and no locations. The **Scale** tab opens the matching card automatically, and **Select existing spool** links a spool without a tag. **Auto-check for new updates** is separate from **Auto Update** under **Update check**. Inactive navigation tabs are easier to see.
- **Scale flows, static IP, scheduled updates & NFC checking order** *(ng.23)* – the Scale tab keeps both cards visible while assigning a spool, uses one button layout for unknown tags and spools without a tag, adds a Back button on the first filament step, and reveals the spool-ID field only after **New by Spool ID**. **Settings › Connection** can use a static IPv4 address with a 60-second DHCP fallback and shows IPv6 read-only. **Settings › Firmware** adds **Auto Update** and a weekday/time schedule for update checks. An unknown NFC tag now shows **Checking NFC...** until the lookup finishes, then **Unknown tag**.
- **Settings accordions fixed, NG branding & Settings reorganisation** *(ng.22)* – fixed the regression from ng.21 where the embedded **Status**, **Backend**, **Logs** and **Firmware** sections in **Settings** stayed empty when opened. The product name shown in the WebUI and on the display is now **SpoolmanScale NG**, and the WebUI header shows only the logo mark. **Settings** gains a **Reboot** button in **System**, a new **WebUI** section (web password and navigation tabs), a collapsible **Themes** section (formerly the *Layout & Theme* link; `/theme` now opens it), and a separate **Backup & Restore** section for the JSON settings backup.

- **Full headless WebUI operation (no display required):** Every scale function from the display UI is now available directly in the browser — including a guided 3-step **Scale Calibration** flow (with live weight, raw ADC reading, shared **Stable**-only badge, and server-side stability enforcement), **Reset calibration & tare** with confirmation, a dedicated **Tare (0 g)** button and **Spool hold time** slider in **Settings › Spools & scale**, **Date format**, **Room temperature unit (°C / °F)**, and **Factory Reset** in **Settings › System**, **Dried today**, **Location picker**, **Empty spool weight** editor, and **Reactivate archived spool** in the **Scale** tab's More Info panel, plus **Spoolman Extra Fields** check & create in **Backend**.

- **Theme support in the NG layout** – the **NG** display layout now uses the selected theme instead of a fixed NG palette, and the WebUI **Scale** tab follows the active theme as well, including the light themes. All of the NG colours live in **NG Dark**, which stays the default and the first entry in the theme lists, so with **NG Dark** selected the NG layout and the Scale tab look the same as before. **NG Dark** can also be used with the **Detail** layout.

- **1:1 NG WebUI Scale tab, NG Dark theme & Navigation Tabs** *(ng.17)* – moved **Scale** before **Status** as the first WebUI tab and redesigned its two cards to match the NG display 1:1 (with a live **Stable** badge when settled and context-dependent action drawers directly below the cards). Added the **NG Dark** OLED-black theme and NVS-backed **Navigation Tabs** visibility toggles on `/theme`, moved the 2-tile **Layout** switcher (**NG** / **Detail** + **Show clock**) into **Settings › Display & Sound**, cleaned up **Status** (merged Heap/PSRAM into **Storage**, added a dedicated **Firmware** card with ESP version & update link, clickable IP/mDNS links), and added a direct-IP check + `SpoolmanScale.bin` guidance on **Firmware** (`/ota`).
- **Display UX polish & OTA redirects** *(ng.17)* – added immediate spinner/busy feedback on the touchscreen during **Create**, **Archive** (transitioning smoothly straight into the NFC tag-release prompt), and **Release**; moved **Firmware Update** to the top of **Settings › System** and returned the **System** tile to bottom-right in **Settings**; enabled HTTP redirect following for GitHub/WebFlasher update checks; and excluded plaintext WebUI passwords from JSON backups.

- **Headless WebUI Scale tab & live Diagnostics card** *(slim.16)* – full remote-display **Scale** tab (`/scale`) replicating both NG main cards in the browser (live net weight, Save, Tare, Set Full Spool, More Info, Unlink, Archive with tag release, Assign / Create Spool), plus a dedicated 6-row live **Diagnostics** card on the **Status** page.
- **256 KB chunked WebUI OTA upload** *(slim.16)* – browser firmware uploads stream in 256 KB chunks with a live progress bar so updates succeed reliably behind reverse proxies like Nginx Proxy Manager without hitting body-size or 60 s timeout limits.
- **Real WebUI password & full out-of-the-box WebUI** *(slim.16)* – supports real 4–64 character passwords configurable directly in WebUI Settings (with emergency one-tap disable kept on the scale display), and enables all WebUI gates by default on fresh installs.
- **WebUI Settings & Layout/Theme catch-up** *(slim.16)* – added Display Brightness, Sound, Energy Timeouts, Language, and **Layout & Theme** (live **NG ↔ Detail** and **Show clock** switches) to the WebUI, renamed *Slim* to **NG** in Display Layout, rendered *Download JSON* as a proper button on its own Backup row, and added `-ng.N` OTA version comparison for seamless upgrades to `v0.9.3-ng.18+`.
- **Streamlined Settings & System menus** *(slim.15)* – **Display**, **Sound** and **Layout** moved into **Settings › System**, and **Deep sleep**, **Dim** and **Screen off** now live together in a dedicated **Settings › System › Energy** screen with a uniform sub-screen header matching *Spools & Scale* and *System*. The empty *Display/Sound* tile was removed from the Settings hub and its slot is reserved for a future menu.
- **Energy sliders: rightmost = Off** *(slim.15)* – **Dim display after**, **Screen off after** and **Deep sleep after** keep their full minute scales, with the **rightmost position** meaning **Off** (mapped to `0` in NVS for full backup/restore compatibility).
- **Archive & NFC tag reuse improvements** *(slim.15)* – replaced the trash-can icon on Archive actions and confirmations with an archive folder icon, updated the tag-release message to *"The NFC tag can be reused."* (DE: *"Der NFC Tag kann erneut verwendet werden."*), added an **Archive** button right next to **Unlink** on the **More Info** screen, and removed the redundant bottom *Close* button from the **Weight Popup** so *Archive* and *Options* share equal width.
- **Boot loop fixed for custom subdomains / hostnames** *(slim.14)* – with a domain in the device name (for example `spoolmanscale.mnet.menrath.net`) and a backend addressed by hostname/SLD instead of an IP address, the scale could reboot repeatedly right after Wi-Fi connected, stuck on the main screen with red *WiFi* and backend badges. Name lookups now use `lwip_getaddrinfo` instead of the Arduino core's `hostByName()`, which could clear the DNS cache without the network stack lock.
- **Web flasher redesigned with version picker** *(slim.14)* – the [web flasher](https://rockybeachradio.github.io/SpoolmanScale-NG/) uses the graphite and blue look and adds a **Firmware version** dropdown to pick any Slim version from `v0.9.3-slim.1` on, with the newest selected by default.
- **Lifting the spool leaves the *Spool by ID* flow** *(slim.13)* – lifting a tagless spool off the scale during *Spool by ID* or the *New / Copy* menu and lists returns to the start screen after the hold time. In the *New / Copy* menu the first tile reads **New from Filament** and wraps to two lines when needed.
- **Top-centre HH:MM clock** *(slim.12)* – live clock on the Slim home screen once NTP is synced, toggleable under **Settings › System › Layout › Show clock**.
- **New spool (maker & filament) & 5-tile New / Copy menu** *(slim.11)* – *New from Filament* tile for unknown NFC tags and tagless spools, *New from database* stays visible alongside active/archived spools, and the New / Copy menu closes when the spool is lifted.
- **Compact Diagnostics screen** *(slim.8)* – under **Settings › System › Diagnostics**: live 1 s overview of Scale (net weight, raw, calibration), NFC reader & last UID, WiFi (SSID, IP, RSSI), active Backend, Free Heap / PSRAM, and System uptime / firmware version.
- **Settings Backup & Restore (JSON)** *(slim.8)* – under **Web UI › Settings › System**: export all NVS settings as `spoolmanscale-backup.json` and restore them anytime (100% NVS-compatible with upstream).
- **Consolidated 7-step Inter typography** *(slim.8)* – 7 Inter sizes (`12 · 14 · 16 · 18 · 22 · 28 · 48 px`, incl. French supplement) save ~280 KB Flash (~60.1% used) while keeping both Slim and Detail layouts proportional.
- **Neutral Graphite colour scheme** *(slim.6)* – pure black / graphite surfaces (`#000000` / `#181B22` / `#2A2F3A`), `#3B82F6` blue accent, `#22C55E` green for active switches and *Save*, amber warnings, red errors, borderless blue `<` back arrows, and Inter typography.
- **Hold time moved to Spools & Scale & scroll-protected sliders** *(slim.5)* – the **0–60 s** *Spool stays shown after lifting* slider lives under **Settings › Spools & Scale** right below *Location on removal*, and vertical list scrolling never accidentally changes a slider value.
- **iOS-style toggle switches, neutral rows, simpler OTA & time zones** *(slim.4)* – compact `51×24` switches on every on/off row, direct GitHub Update screen with *Upload via web browser* button, calm **✓ Saved** feedback on screen 3, 250 ms anti-flicker debounce at 0 s hold time, and city-labelled UTC time zones.
- **Slim / Detail live switch** – under **Settings › System › Layout**. Slim is the default; *Detail* restores the unchanged original display immediately without rebooting.
- **German, English, French** – all Slim layout texts follow the scale's language, just like the original.
- **Own updates** – the scale's update button and update check pull firmware directly from this repository.

# Simplified UI

> [!NOTE]
> **SpoolmanScale NG** ([rockybeachradio/SpoolmanScale-NG](https://github.com/rockybeachradio/SpoolmanScale-NG), branch `main`) builds on SpoolmanScale **v0.9.3** and adds a decluttered main display. Versions follow the upstream base version plus a suffix, e.g. `v0.9.3-slim.16` (transitioning to `v0.9.3-ng.18+`).

The **Slim layout** shows just two large cards on the 480×320 display: on the left *which spool* is on the scale, on the right *how much is left on it*. Everything else (details, location, drying, AMS …) is one tap on the left card or the gear icon away. A small **HH:MM clock** sits in the top centre of the header (hidden until the time is synced; switch it off under *Settings › System › Layout › Show clock*).

| | |
|---|---|
| <img src="docs/slim-ui/01-no-spool.png" width="360"><br>**1 · No spool** – scale empty. Right: tap to tare. Connection problems show up as small status pills in the **top-left corner** (see below); an available update appears there too, as a tappable **↓ Update** pill that jumps straight to the GitHub update screen.<br><br><img src="docs/slim-ui/01b-no-spool-badges.png" width="360"><br>**1 · No spool, with status pills** – problems with **WiFi** (red), **Bluetooth** (red) or **FilaMan / Spoolman** (amber) appear as pills in the top-left corner and disappear again once the connection is back. When a new firmware is available, the amber clickable **↓ Update** pill joins them (State 1 only). | <img src="docs/slim-ui/02a-no-nfc-tag.png" width="360"><br>**2a · Spool without NFC tag** – tapping the left card opens *Spool by ID*. Right: the gross weight. |
| <img src="docs/slim-ui/02b-unknown-nfc.png" width="360"><br>**2b · Unknown NFC tag** – tapping the left card opens the *New / Copy* menu (new spool by maker & filament, copy by Spool ID, link by Spool ID, copy active spool, copy archived spool, new from database); the tag on the scale is linked to the spool you pick or create. | <img src="docs/slim-ui/03-spool-recognized.png" width="360"><br>**3 · Spool recognized** – left card in the filament colour, right: net weight, progress bar and a green bar to save the weight. **Tapping the left card opens the spool / filament details** (*More Info*), and **tapping the right card opens the Weight Popup**. |
| <img src="docs/slim-ui/04-spool-removed.png" width="360"><br>**Spool removed** – after lifting the spool, a countdown appears on the right. Tapping *Back to Home* ends the wait at once; if the spool is put back in time, the card disappears again. With a hold time of 0 s the scale returns to *No spool* immediately, without this card. | |

## Menus behind the left card

| | |
|---|---|
| <img src="docs/slim-ui/05-spool-by-id.png" width="360"><br>**2a → Spool by ID** – tapping the left card of *Spool without NFC tag* opens the number pad. Type the spool ID (shown in Spoolman / FilaMan and on the label) and tap *Search*; with an empty field the button reads **+ New spool** and starts the *New / Copy* menu instead. | <img src="docs/slim-ui/06-new-copy-menu.png" width="360"><br>**2b → New / Copy menu** – tapping the left card of *Unknown NFC tag* opens this menu: **New from Filament** (maker & filament), **Copy by Spool ID**, **Link by Spool ID**, **Copy active spool**, **Copy archived spool** and **New from database** (filament database, when your backend provides one). The tag on the scale is linked to whatever you pick or create. |
| <img src="docs/slim-ui/11-new-spool-maker.png" width="360"><br>**New spool from filament · step 1: manufacturer** – the *New / Copy* menu can also **create brand-new spools for filaments that already exist**. Started from *+ New spool* on the ID pad, the menu offers **New from Filament**; step 1 lists the manufacturers stored in FilaMan or Spoolman. | <img src="docs/slim-ui/11-new-spool-picker.png" width="360"><br>**New spool from filament · step 2: filament** – strictly the chosen manufacturer's filaments, including filaments that have no spool yet, with colour swatch, material and name. Tap one and confirm: the new spool is created in FilaMan / Spoolman and the NFC tag on the scale is linked to it. |

## Archiving & NFC Tag Reuse

| | |
|---|---|
| <img src="docs/slim-ui/14-weight-popup.png" width="360"><br>**Weight Popup** – tapping the right card opens the Weight Popup to save the net weight, toggle *Spool in bag* or *Auto-weight*, open tare **Options**, or **Archive** an empty spool (with a clean archive folder icon and no redundant bottom *Close* button, since the top-right **X** already closes it). *Archive* opens one dialog before anything is changed: **Archive and release tag**, **Archive, keep tag** or **Cancel**. The tag options appear only when the spool has a tag. | <img src="docs/slim-ui/15-more-info-archive.png" width="360"><br>**More Info: Archive & Unlink** – tapping the left card opens *More Info*, now featuring **Archive** right next to **Unlink** (when the spool is not yet archived). **Archive** starts the full archive + tag-reuse flow; **Unlink** only detaches the NFC tag while keeping the spool active (useful if a tag was linked to the wrong spool or needs to be moved). |

## Settings

| | |
|---|---|
| <img src="docs/slim-ui/05-settings-hub.png" width="360"><br>**Settings Hub** – three focused tiles (**Connection**, **Spools & Scale**, **System**), with the fourth slot cleanly reserved for a future menu. | <img src="docs/slim-ui/13-system-menu.png" width="360"><br>**Settings › System** – **Display**, **Energy**, **Sound** and **Layout** live directly inside *System* alongside Web, Firmware Update, Language, Info and Diagnostics, sharing the same clean sub-screen header. |
| <img src="docs/slim-ui/09-settings-timeouts.png" width="360"><br>**Settings › System › Energy** – scroll-protected sliders for **Dim display after** (1–15 min), **Screen off after** (2–30 min) and **Deep sleep after** (3–120 min). Dragging any slider all the way to the **right** sets it to **Off** (keeping WiFi & backend online when Deep sleep is Off). | <img src="docs/slim-ui/07-settings-layout.png" width="360"><br>**Settings › System › Layout** – switch live between the **NG** two-card main screen and **Detail**, the unchanged original display. The **Show clock** switch below turns the top-centre clock of the Slim screen on or off. |
| <img src="docs/slim-ui/08-settings-switches-slider.png" width="360"><br>**iOS-style switches and the hold-time slider** (*Settings › Spools & Scale*) – every on/off option has a switch on the right of its row (here *Location on removal* with its **?** help circle). Right below sits the **0–60 s** slider *Spool stays shown after lifting*. | <img src="docs/slim-ui/10-github-update.png" width="360"><br>**Firmware Update → GitHub Update** – tapping *Firmware Update* under *System* opens **GitHub Update** directly and **automatically checks GitHub** for a new version as soon as WiFi is up. *Check for Updates* sits side by side with **Upload via web browser**, and the *Auto check* / *Pre-release* options below are iOS-style switches. |
| <img src="docs/slim-ui/16-diagnostics.png" width="360"><br>**Settings › System › Diagnostics** – a compact live overview, refreshed every second (green **Live** pill in the header), with one status row each for **Scale** (net weight, raw reading and calibration factor), **NFC Reader** (ready or offline, plus the last UID read), **WiFi** (signal strength, SSID and IP address), **Backend** (online or offline, with the backend name and host), **Memory** (free heap, its minimum and free PSRAM) and **System** (uptime, firmware version, CPU clock and reset reason). A coloured dot and badge on each row show at a glance whether everything is healthy. In addition, the main screen automatically shows a diagnosis banner when it detects a problem such as a missing scale or NFC reader, an inverted or unstable load cell or a zero point that is off; tapping the banner opens a popup that explains the cause and how to fix it. | |

# Web Interface

The built-in WebUI is enabled out of the box after installation (Settings, Maintenance, and Status are immediately available) and can be protected with a **real password** (4–64 printable characters: letters, digits, symbols). If you ever forget the WebUI password, you can always disable it directly on the scale's touchscreen under *Settings › System › Web Interface*.

| | |
|---|---|
| <img src="docs/webui/01-scale-tab.png" width="420"><br>**Scale Tab (Landing Page / Remote Display)** – save weight with or without subtracting the bag weight; primary landing page (`/`) matching the two-card NG display 1:1: full filament-colored spool card and live **Net Weight** card with **Stable** badge, blue progress bar, and green save buttons, a live backend-unreachable warning banner above the cards when offline, and a guided 3-step **New from Filament** picker (**Manufacturer → Filament → Create Spool**) plus context panels directly below the cards.| <img src="docs/webui/02-status-diagnostics.png" width="420"><br>**Settings › Status & Consolidated Admin Accordions** – **Status**, **Backend**, **Logs**, and **Firmware** live as collapsible accordions inside **Settings** (always positioned on the far right of the top bar), with clickable IP and mDNS/hostname links, Heap & PSRAM in **Storage**, dedicated **Firmware** status, and direct URLs (`/ota`, `/status`, `/backend`, `/logs`) jumping straight to their section.|
| <img src="docs/webui/03-settings-system.png" width="420"><br>**Settings › System** – Language, date format, room temperature unit, time zone, NFC reset check, a link to the deep-sleep setting in **Display & Sound**, a **Reboot** button with confirmation, and Factory Reset. The header shows only the logo mark.| <img src="docs/webui/04-layout-theme.png" width="420"><br>**Settings › Themes** – collapsible theme picker embedded in Settings (`/theme` opens this section) with **NG Dark** listed first (featuring an accurate 2-card NG display preview and full OLED-black WebUI palette matching the display) alongside all classic palettes. The **Navigation Tabs** switches moved to the new **WebUI** section.|
| <img src="docs/webui/05-firmware-chunked-ota.png" width="420"><br>**Firmware › Chunked OTA & Direct-IP Guidance** – 256 KB chunked browser uploads with live progress bar, direct-IP detection with a one-click `http://<device-ip>/ota` link, and clear guidance to select `SpoolmanScale.bin` (not `*_factory.bin`).| <img src="docs/webui/06-scale-calibration-headless.png" width="420"><br>**Settings › Spools & Scale (Headless Calibration, Tare, Reset & System)** – guided 3-step load-cell calibration with live weight, raw ADC readout, shared **Stable** badge (buttons gated until stable + server-side HTTP 409 check), dedicated **Tare (0 g)**, **Spool hold time** slider, **Reset calibration**, plus **Date format**, **Room temperature unit**, and **Factory Reset** in **System**.|

| | |
|---|---|
| <img src="docs/webui/09-link-by-id-preview.png" width="420"><br>**Link by Spool ID / Copy by Spool ID** – the selected spool is loaded and shown as a preview before linking or copying. **Back** returns to the ID input.| <img src="docs/webui/10-settings-logs.png" width="420"><br>**Settings › Logs** – **Backend requests (last 10 min)** lists the recent backend requests, their count and the last result.|

| <img src="docs/webui/07-settings-webui.png" width="420"><br>**Settings › WebUI** – the web password and the **Navigation Tabs** switches for the optional top-bar tabs (**Tags**, **Empty Spools**, **Printer**, **Labels**, **Drying**).| <img src="docs/webui/08-settings-backup.png" width="420"><br>**Settings › Backup & Restore** – JSON settings backup download and restore, in its own collapsible section.|

# Upstream Readme
The original upstream README can be found on the `upstream` branch: https://github.com/rockybeachradio/SpoolmanScale-NG/tree/upstream

# Syncing & Merging Upstream Releases

This repository uses two long-lived branches so upstream updates stay easy to merge:

- **`main`** – **SpoolmanScale NG** (default branch, includes the Slim UI, Web Flasher and all NG improvements).
- **`upstream`** – clean 1:1 mirror of `Niko11111/SpoolmanScale` (`main`), never modified directly.

### Step-by-step: merging a new upstream release (e.g. `v0.9.4`)

1. **Add the upstream remote once** (if not already configured):
   ```bash
   git remote add upstream https://github.com/Niko11111/SpoolmanScale.git
   ```
2. **Fetch upstream commits & tags and fast-forward the `upstream` mirror branch:**
   ```bash
   git fetch upstream --tags
   git checkout upstream
   git merge --ff-only upstream/main
   git push origin upstream
   ```
3. **Merge the new upstream release tag into `main`:**
   ```bash
   git checkout main
   git merge v0.9.4
   ```
   Resolve any merge conflicts in UI/settings files while keeping the Slim-UI changes and live **Slim ↔ Detail** switch intact.
4. **Bump the version** in `src/app_config.h` using the upstream base version plus `-slim.<N>` (for example `v0.9.4-slim.1` for the first NG build on `v0.9.4`, or `v0.9.3-slim.<N+1>` for NG-only updates).
5. **Build and run the layout fit check:**
   ```bash
   pio run
   python3 tools/fit_check.py --gate
   ```
   Ensure **0 build errors** and **0 fit-check violations** across German, English and French.
6. **Update Web Flasher & publish:** copy the new firmware binary into `webflasher/SpoolmanScale.bin` and `webflasher/versions/<version>.bin`, update `webflasher/manifest-<version>.json`, `index.html`, `manifest.json` and `version.json`, commit, tag `<version>`, push `main` + tag, and publish the GitHub Release with both `SpoolmanScale.bin` and the merged factory `.bin`.
