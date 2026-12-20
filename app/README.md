# ID6 Installer

A desktop app for **macOS and Windows** that checks whether your BMW/Supra NBT Evo (iDrive 6) head unit is compatible, installs or removes apps from `packages/`, and creates verified backups so you can restore your head unit at any time.

> **Important safety notes**
> - Always keep the car **parked** with **iDrive awake** during every step.
> - Do not unplug the cable or turn off the car while an install, uninstall, or restore is running.
> - Only install apps you plan to use. Choose at most **one** tuning suite (**MHD+ Suite**, **Bootmod3 Suite**, or **MG Flasher**).
> - For **xDrive Control**, the car must be in **Park with zero speed** (and engine off on supported DSC models) before switching between AWD and RWD.
> - **HUD-Deck disclaimer:** HUD-Deck (v0.8.0) is for **F-series BMW optical MOST HUD clusters only** (`HUDTerminal` `82/00` / `82/02`, e.g. F15, F30, 6WA/6WB). It does **not** work on **G-series BMWs or the J29 GR Supra** (Ethernet KOMBI / SOME/IP clusters have no MOST `HUDTerminal`; J29 Supra owners should use `supra-native-hud` instead). Compiled HUD-Deck binaries are not bundled in the git `packages/` folder—installing it requires `packages/huddeck.zip`.

---

## What You Need

1. **A laptop:** **macOS** (Apple Silicon or Intel) or **Windows 10 / 11** (x64 or ARM64).
2. **A wired BMW ENET cable** (OBD-II to Ethernet), plus a USB-C/USB-A to Ethernet adapter if your laptop does not have an Ethernet port.
3. **[Bavarian SSH Client](https://ssh.bavarian-aa.uk/)** (available for both macOS and Windows) to temporarily unlock SSH on the head unit. This installer does **not** unlock SSH itself.

---

## Part 1A: One-Time Setup on macOS

You only need to do these steps once on your Mac.

### 1. Open Terminal
Press **Command (`⌘`) + Space**, type **Terminal**, and press **Return**.

### 2. Install Apple Command Line Tools
Paste this into Terminal and press **Return**:

```sh
xcode-select --install
```

If a pop-up window asks to install the tools, click **Install** and wait for it to finish. (If it says they are already installed, move on.)

### 3. Install Node.js
1. Go to [https://nodejs.org](https://nodejs.org) and download the **LTS** macOS installer (`.pkg`).
2. Open the downloaded file and click through the installer.

### 4. Install Rust
Paste this into Terminal and press **Return**:

```sh
curl --proto '=https' --tlsv1.2 -sSf https://sh.rustup.rs | sh
```

When prompted, press **Return** to choose option `1` (default install). When it finishes, **quit Terminal (`⌘Q`) and reopen Terminal** so the new tools are available.

### 5. Download This Project
- On GitHub, click the green **Code** button → **Download ZIP**, then double-click the ZIP in your **Downloads** folder to unzip it.
- *(Or if you use git: `git clone <repo-url>`.)*

### 6. Install App Dependencies
In Terminal, move into the `app` folder inside the project you just unzipped.
*(Tip: type `cd ` with a space after it, drag the `app` folder from Finder into the Terminal window, and press **Return**.)*

Then run:

```sh
npm install
```

### macOS Network & Permission Notes
- **Ethernet adapter IP:** in **System Settings → Network**, your USB Ethernet adapter should show **Connected** (or **Self-Assigned IP**) with an IP starting with `169.254.x.x` once plugged into the car. Leave IPv4 set to **Using DHCP** (macOS falls back to `169.254.x.x` automatically).
- **Local Network permission (macOS 15+):** if macOS prompts *"Allow ID6 Installer / Terminal to find devices on local networks?"*, click **Allow**.
- **Wi-Fi / VPN:** if connecting fails, temporarily turn off Wi-Fi and any VPN so traffic routes cleanly over the wired ENET adapter.

---

## Part 1B: One-Time Setup on Windows 10 / 11

You only need to do these steps once on your Windows PC. *(Windows uses a built-in pure-Rust SSH client, so you do not need to configure OpenSSH or PuTTY.)*

### 1. Install Microsoft C++ Build Tools (required by Rust/Tauri)
1. Download the [Visual Studio Build Tools](https://visualstudio.microsoft.com/visual-cpp-build-tools/) installer and run it.
2. Check **Desktop development with C++** and click **Install**.
3. *(Windows 10 only)* Make sure [Microsoft Edge WebView2 Runtime](https://developer.microsoft.com/en-us/microsoft-edge/webview2/) is installed (Windows 11 already includes it).

### 2. Install Node.js
1. Go to [https://nodejs.org](https://nodejs.org) and download the **LTS** Windows installer (`.msi`).
2. Run it and accept the default options.

### 3. Install Rust
1. Go to [https://rustup.rs](https://rustup.rs) and download **`rustup-init.exe`**.
2. Run it and press **Enter** to choose option `1` (default install).
3. Close any open terminal windows when finished.

### 4. Download This Project
- On GitHub, click the green **Code** button → **Download ZIP**, right-click the downloaded ZIP → **Extract All…**.
- *(Or if you use git: `git clone <repo-url>`.)*

### 5. Install App Dependencies
1. Open **Windows Terminal** or **PowerShell** (Start menu → type `PowerShell`).
2. Move into the `app` folder inside the extracted project *(tip: type `cd ` with a space, drag the `app` folder from File Explorer into the PowerShell window, and press **Enter**)*:
   ```powershell
   cd C:\Users\<YourName>\Downloads\ID6_apps_kdub\app
   ```
3. Run:
   ```powershell
   npm install
   ```
   *(If PowerShell says running scripts is disabled on this system, run `Set-ExecutionPolicy -Scope CurrentUser RemoteSigned`, press `Y`, then run `npm install` again.)*

### Windows Network & Firewall Notes
- **Ethernet adapter IP:** after plugging the ENET cable into the parked car, wait **15–30 seconds** for Windows to assign an automatic `169.254.x.x` IP. You can verify by running `ipconfig` in PowerShell and looking for an Ethernet IPv4 address starting with `169.254.`.
- **Windows Firewall:** if Windows prompts to allow network access for **ID6 Installer**, check **Private networks** and click **Allow**.
- **Wi-Fi / VPN:** if connecting fails, temporarily turn off Wi-Fi, VPNs, and third-party firewalls so traffic routes over the ENET cable.

---

## Part 2: Starting the Installer (macOS & Windows)

Whenever you want to open the installer, open Terminal (macOS) or PowerShell (Windows), `cd` into the `app` folder, and run:

```sh
npm run tauri dev
```

- The **very first time** you run this, your computer compiles the app — this takes about **1–3 minutes**.
- Every time after that, the installer window opens in a few seconds.

*(Optional: to build a standalone clickable installer so you don't need a terminal later, run `npm run tauri build` from the `app` folder:
- **macOS:** creates `.app` / `.dmg` under `app/src-tauri/target/release/bundle/macos/`
- **Windows:** creates `.msi` / `.exe` under `app/src-tauri/target/release/bundle/msi/` and `nsis/`)*

---

## Part 3: Installing Apps on Your Car

### Step 1: Connect the Cable and Unlock Temporary SSH
1. Park the car and wake up iDrive (press Start/Stop without pressing the brake, or leave the car parked with iDrive awake).
2. Plug the **ENET cable** into your car's OBD-II port and into your computer's Ethernet adapter.
3. Wait **15–30 seconds** for your computer to assign itself a `169.254.x.x` address.
4. Open **Bavarian SSH Client** and choose **Enable SSH**.
5. Wait until it says SSH is enabled, and note the **head unit IP address** it shows (commonly `169.254.199.119` or `169.254.199.99`) and its **SSH fingerprint**.
   - *Temporary SSH turns off automatically whenever iDrive reboots.*

### Step 2: Prepare & Connect in ID6 Installer
1. On **1. Prepare**, read and check all three boxes, then click **Continue**.
2. On **2. Connect**:
   - Check the top line — it should show your detected ENET adapter (`169.254.x.x`).
   - Type your head unit's IP address into **Head unit SSH address** and click **Connect**.
   - Confirm the **Host key fingerprint** matches what your unlock tool reported.
   - Leave **Password** blank (the installer automatically uses the standard head-unit password). Only enter a password if your unit uses a different one.
   - *(Recommended before your first install)* Click **Backups & restore** → **Back up now** to save a clean baseline backup first.
   - Click **Trust and run check**.

### Step 3: Compatibility Check
- The installer reads your firmware version, both framework file hashes, and display resolution without changing anything on the car.
- If the result says **Supported**, click **Choose apps**.
- If it says **Porting needed** or **Unknown firmware**, click **Export report** to save a JSON file to your **Downloads** folder and do not force an install.

### Step 4: Choose Apps and Install
1. Leave **Operation** set to **Install**.
2. Select at most **one** tuning suite (**MHD+ Suite**, **Bootmod3 Suite**, **MG Flasher**, or **No tuning suite**).
3. Check the independent apps you want (such as **BoostDeck**, **ShiftDeck**, **Engine Fault Codes**, **LaunchDeck**, **WarmDeck**, **SportDeck**, **DPFDeck**, **HybridDeck**, **xDrive Control**, **BEAMer**, **Road Jet**, or **iDrive Appearance**).
4. Leave **Diagnostic gateway IP** blank unless your car uses a different gateway than the default `169.254.21.3`.
5. Click **Install selected apps**, then click the confirmation button (**Confirm: the car stays parked with iDrive awake**).
6. Wait for the **Install complete / Verified** screen. Do not close the app or unplug the cable while it is working.

### Step 5: Restart iDrive
1. While still parked, press and hold the **volume knob** on the dash (~30 seconds) until the iDrive screen goes completely black and restarts.
2. Wait for iDrive to boot back up, then open **My Vehicle** to find your newly installed apps.

---

## Backing Up, Uninstalling, and Restoring

Everything the installer modifies is backed up automatically beforehand—both on the head unit (`/var/opt/hmi/data/ID5/ID6Installer/backups/<id>`) and on your computer:
- **macOS:** `~/Library/Application Support/dev.id6apps.installer/backups/<id>`
- **Windows:** `%APPDATA%\dev.id6apps.installer\backups\<id>` (usually `C:\Users\<YourName>\AppData\Roaming\dev.id6apps.installer\backups\<id>`)

- **To uninstall specific apps:** connect to the car, go to **Choose apps**, change **Operation** to **Uninstall**, select the apps to remove, click **Uninstall selected apps**, confirm, and restart iDrive.
- **To restore a previous state (including returning to stock):**
  1. Re-enable temporary SSH if iDrive has rebooted.
  2. On **2. Connect**, click **Backups & restore**.
  3. Find the backup you want and click **Restore** → **Confirm restore**.
     - Restoring puts every app listed in that backup back to its exact saved state (including removing any apps that weren't installed at that time).
     - If the backup was deleted from the head unit, the installer automatically re-uploads it from your computer's copy.
  4. Hold the volume knob to restart iDrive while parked.
- **To delete old backups:** in **Backups & restore**, click **Delete** → **Confirm delete**. Deleting the last backup also removes the `ID6Installer` folder from the head unit. Leave *"Also delete the copy on this computer"* unchecked if you want to keep a safety copy on your computer.

---

## Troubleshooting

- **"No 169.254.x.x ENET adapter detected"**
  - Make sure the ENET cable is firmly seated at both ends and iDrive is awake.
  - Wait 20–30 seconds after plugging in for macOS or Windows to assign a self-assigned link-local (`169.254.x.x`) IP.
  - On **Windows**, run `ipconfig` in PowerShell to verify your Ethernet adapter shows an Autoconfiguration IPv4 Address starting with `169.254.`. If your adapter has a static IP set, switch IPv4 back to **Automatic (DHCP)**.
  - If you are connected to Wi-Fi or a VPN, temporarily turn them off so traffic routes over the ENET adapter.
- **"Connection refused" on port 22**
  - Temporary SSH is not enabled (or closed after iDrive restarted). Run **Enable SSH** again in Bavarian SSH Client.
  - If your car has two head-unit IPs (e.g. `169.254.199.119` for `hu-omap` and `169.254.199.99` for `hu-jacinto`), try the other IP shown by Bavarian SSH Client. Both are supported (`hu-omap` is faster when available).
  - On **Windows**, check that Windows Firewall (or any third-party antivirus/firewall) isn't blocking **ID6 Installer** on private networks.
- **PowerShell blocks `npm` on Windows (`running scripts is disabled`)**
  - Run `Set-ExecutionPolicy -Scope CurrentUser RemoteSigned` once in PowerShell, press `Y`, then retry `npm install` / `npm run tauri dev`.
- **Sharing logs if something goes wrong**
  - On **2. Connect**, click **Save diagnostics file for a bug report**. It creates one `.txt` file in your **Downloads** folder (passwords and uploaded file contents are never logged).
  - You can also click **Open logs folder** to view individual run logs.

---

## How It Stays Safe (Under the Hood)

- Re-runs the compatibility check before every install and refuses unless the head unit matches an approved framework pair and supported display layout.
- Verifies package `SHA256SUMS` before uploading and refuses if another installed app already uses a conflicting connector ID.
- Uses a single multiplexed SSH connection (ControlMaster on macOS/Linux; pure-Rust `russh` on Windows) with batched uploads to a staging folder outside `Plugins`, sets worker permissions, and verifies every file byte-for-byte before publishing.
- Publishes atomically under an install lock that rolls back automatically if any step fails.
- Automatically detects split-node (`hu-jacinto`) units and forwards file operations to `hu-omap`.
- Settings stored outside plugin folders are not backed up.

---

## For Developers

Run unit tests (Rust):

```sh
cargo test --manifest-path src-tauri/Cargo.toml
```

Type-check and build the frontend:

```sh
npm run build
```

Regenerate `src-tauri/profiles.json` after pulling updates to `source/docs/installer-profiles.json`:

```sh
python3 scripts/gen_profiles.py
```
