# T9 Tether

Menu bar app for macOS that uses an **RNDIS USB tether** (Franklin T9 hotspot, Android phones) as the Mac's internet connection.

macOS has no RNDIS driver, and HoRNDIS does not work on new macOS versions. T9 Tether does not use a kext. It runs in user space:

```
T9 ──USB (RNDIS)──► t9tetherd (IOKit USB, DHCP, ARP) ──► utunN interface ──► macOS
```

- Target: macOS 13+ (tested target: Sonoma 14, 2019 Intel MacBook Air). Universal binary (Intel + Apple silicon).
- SIP stays on. No kernel extension. No paid services.
- Needs your admin password at each connect (to make the network interface and set routes/DNS).

## Install

1. Get the zip from **Actions → build → Artifacts**, or from **Releases** (tag `v*` to make one).
2. Unzip. Move `T9Tether.app` to `/Applications`.
3. The app is not notarized. Remove the quarantine flag once:
   ```bash
   xattr -dr com.apple.quarantine /Applications/T9Tether.app
   ```
4. Open the app. An antenna icon shows in the menu bar.

## Use

1. Connect the T9 to the Mac with a USB **data** cable.
2. On the T9, turn on **USB tethering** (Settings → USB tethering / Connections).
3. Click the menu bar icon → **Connect** → enter your admin password.
4. Status goes *Waiting for device* → *Connecting* → *Connected* (green).

If you unplug the T9, the helper waits and reconnects when you plug it in again. **Disconnect** removes the routes and DNS settings.

Menu items:
- **Log** – opens `~/Library/Application Support/T9Tether/t9tetherd.log`.
- **USB devices** – lists USB devices and interface classes (use this if the T9 is not found).
- **Launch at login** – starts the menu bar app at login.

## Command line

The helper works without the app:

```bash
/Applications/T9Tether.app/Contents/MacOS/t9tetherd --list         # show USB devices
sudo /Applications/T9Tether.app/Contents/MacOS/t9tetherd            # connect; Ctrl-C to stop
```

Options: `--vid HEX --pid HEX` (use one device), `--no-dns`, `--no-default-route`, `--status FILE`, `--stop-file FILE`, `--owner-pid PID`.

## How it works

| Part | File | Job |
|---|---|---|
| USB / RNDIS | `daemon/usb_rndis.c` | Finds the RNDIS control + data interfaces (classes `E0/01/03`, `02/02/FF`, `EF/04/01`), switches USB configuration if needed, sends INIT / QUERY MAC / SET filter, wraps Ethernet frames in RNDIS packets on the bulk pipes. |
| Network | `daemon/net.c` | DHCP client, ARP, IPv4 between Ethernet and utun. |
| Interface | `daemon/utun.c` | Makes a `utunN` interface. |
| Control | `daemon/main.c` | Sets IP, routes (`0/1` + `128/1` through utun), DNS (via `scutil`, `OverridePrimary`), status file, reconnect loop. |
| UI | `app/T9TetherApp.swift` | SwiftUI menu bar app. Starts the helper with admin rights via AppleScript. |

Limits: IPv4 only (IPv6 is dropped). The Mac's Wi-Fi can stay on; tether routes take priority while connected.

## Troubleshooting

- **"Looking for T9" forever**: click **USB devices**. You need an interface marked `RNDIS control`. If none, USB tethering is off or the cable is charge-only.
- **"Interface busy" / open failed**: another driver holds the interface (e.g. an old HoRNDIS install). Remove it: `sudo kextunload -b com.joshuawise.kexts.HoRNDIS`, then delete it from `/Library/Extensions`.
- **No DHCP reply**: toggle USB tethering off/on on the T9, then reconnect.
- **Connected but no web pages**: check `scutil --dns` and `netstat -rn | grep utun`. Try `ping 8.8.8.8` to tell routing from DNS problems.

## Build

On GitHub: push to `main` → Actions builds `T9Tether-<version>.zip`. Push a tag `vX.Y.Z` to make a release.

On a Mac with Xcode command-line tools (`xcode-select --install`):

```bash
bash scripts/build.sh      # → build/T9Tether.app and build/T9Tether-0.1.0.zip
```
