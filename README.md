# Project Phoenix

New firmware for the Sonos **ZonePlayer 100 (ZP100)**, a 2005-era amplified player that Sonos no longer supports. Project Phoenix replaces the stock software with Linux 6.6 and turns the ZP100 into a network receiver for today's apps:

- **SendSpin** (Music Assistant)
- **Chromecast** audio
- **AirPlay**
- **Sonos S1** (UPnP, for the S1 controller)
- **Line In**, played with a few milliseconds of delay and shared with Music Assistant as a SendSpin source

The original hardware still does the work: the TI DSP, the Cirrus DAC, the Class-T amplifier and the front-panel buttons and LED. A web dashboard on the speaker sets it up, and each app can be updated over the air from this repository.

This repository holds the built firmware, the apps, the ESP32 probe firmware and the documentation. Nothing here comes from Sonos.

> **Not affiliated with Sonos, Inc.** "Sonos" and "ZonePlayer" are trademarks of Sonos, Inc. and are used here only to name the hardware this firmware runs on. Installing it erases the speaker's stock firmware. You do this at your own risk.

**Have an Android TV box?** [SendSpin TV Source](AndroidTV/README.md) sends its sound to SendSpin speakers, including the ZP100.

**Have Home Assistant?** [Penny](HomeAssistant/penny/README.md) is an assistant you chat with, which controls your home and can play Music Assistant on your speakers. Add this repository to Home Assistant's app store to install it. You can also talk to her from a [Windows PC](HomeAssistant/penny-listener/README.md) or an [Android phone](HomeAssistant/penny-android/README.md). [Xtream Tunnel](HomeAssistant/xtream-tunnel/README.md) puts your own Xtream TV service on every screen through a VPN, with a TV guide and recordings. The same repository has [The Peeps](HomeAssistant/the-peeps/README.md), two voices that answer questions about your home and argue about it, in strong language.

![Project Phoenix dashboard](docs/images/dashboard-overview.png)

---

## Contents

1. [What is in this repository](#1-what-is-in-this-repository)
2. [Hardware you need](#2-hardware-you-need)
3. [Safety](#3-safety)
4. [Wiring: UART (J1000)](#4-wiring-uart-j1000)
5. [Wiring: JTAG / H-UDI (J1008) and the ESP32 probe](#5-wiring-jtag--h-udi-j1008-and-the-esp32-probe)
6. [Flash the ESP32 probe](#6-flash-the-esp32-probe)
7. [Install or upgrade the firmware](#7-install-or-upgrade-the-firmware)
8. [First start and the dashboard](#8-first-start-and-the-dashboard)
9. [Updating apps over the air](#9-updating-apps-over-the-air)
10. [Using your own repository](#10-using-your-own-repository)
11. [The DSP firmware](#11-the-dsp-firmware)
12. [Firmware updates and rollback](#12-firmware-updates-and-rollback)
13. [NAND layout](#13-nand-layout)
14. [Source code and licences](#14-source-code-and-licences)

---

## 1. What is in this repository

What changed in each release is in [CHANGELOG.md](CHANGELOG.md).

```text
ZP100/
  images/     Linux kernel and root filesystem for a full install
              zp100-uart-kernel.bin, zp100-uart-rootfs.bin, release.txt, SHA256SUMS
  apps/       the updatable apps, one SH-4 binary each, and index.txt
              (the speaker reads index.txt to offer updates)
  firmware/   install0.bin, the bare-metal NAND installer
  esp32/      firmware for the classic ESP32 H-UDI (JTAG) probe
  tools/      PC tools: payload server, install0 config and loader, layout, DSP extract and install
  source/     what the GPL requires: Buildroot external tree, kernel patches
              and configs, BusyBox config, package versions
AndroidTV/    SendSpin TV Source, an Android TV app that sends a TV box's sound to
              SendSpin speakers: the APK and its instructions
HomeAssistant/
  penny/      Penny, a Home Assistant app: a chat assistant that controls your home
  penny-listener/  Hey Penny, a Windows program to talk to her by voice
  penny-android/   her Android app: the APK and its instructions
  the-peeps/  The Peeps, a Home Assistant app: two voices that answer you and argue
  xtream-tunnel/     Xtream Tunnel, a Home Assistant app: TV through a VPN, with a guide and recordings
  xtream-multicast/  its helper, which sends channels to your network as multicast
repository.yaml  lets Home Assistant's app store read this repository
docs/dsp-profiles.md  guide to the DSP Profiles card: amplifiers, valve warmth, speakers, EQ and API
docs/images/  wiring diagrams and dashboard screenshots used in this README
```

Every folder has a `SHA256SUMS` file, and `images/release.txt` names the release. The apps in `ZP100/apps/` are always built together with the images in `ZP100/images/`.

| App | Binary | What it does |
|---|---|---|
| SendSpin | `zp100-sendspin` | Music Assistant / SendSpin player |
| Chromecast | `zp100-cast` | Cast audio receiver |
| AirPlay | `zp100-airplay` | AirPlay audio receiver |
| Sonos S1 | `zp100-sonos` | UPnP renderer for the Sonos S1 controller |
| Hardware | `zp100d` | Front panel, volume, amplifier, standby, M16 link |

---

## 2. Hardware you need

| Item | Notes |
|---|---|
| Sonos ZP100 | Lid off. The board runs on its own power supply throughout |
| 3.3 V USB-UART adapter | FTDI FT232R or similar. **3.3 V TTL only.** Never RS-232 or 5 V |
| Classic ESP32 DevKit | 38-pin, ESP32-D0WD (not an S2, S3 or C3). It becomes the JTAG probe |
| Dupont jumper wires | Female ends for the DevKit; J1008 is an unpopulated footprint, so solder a 2×7 0.1" header or use test hooks |
| PC | Linux, or Windows with WSL2. Python 3 with `pyserial` and `esptool` |
| Ethernet | The PC and the speaker on the same wired network during an install, and for the speaker's first start until Wi-Fi is set up |

![UART and JTAG roles](docs/images/bench-overview-uart-jtag.png)

The two USB links do different jobs:

- **J1000 (UART)** prints text: the Rincon bootloader, install0's progress and the Linux console. 38400 8N1.
- **J1008 (H-UDI / JTAG)**, through the ESP32, controls the CPU: it halts it, sets up SDRAM, loads install0 into RAM and starts it. The ESP32 console runs at 115200 8N1.

---

## 3. Safety

- **Mains:** the ZP100 has a mains power supply inside. Unplug it and wait at least 10 minutes before opening the case. Measure the supply's large capacitors and make sure they are below 5 V DC before you touch anything.
- **Power:** power the speaker from its own supply, and the UART adapter and ESP32 from USB. **Connect ground only** between them. Leave the adapter's VCC and the ESP32's 3.3 V and 5 V pins unconnected.
- **Logic levels:** J1000 and J1008 are 3.3 V. A 5 V adapter can destroy the SH7751R CPU.
- **Reset:** never drive J1008 hole 13 (RESET). It goes to ESP32 GPIO34, which can only be an input.
- **Rincon menu:** do **not** use the Rincon bootloader's `p` (program) command. Nothing in this procedure needs it.
- **Ports:** close any other serial monitor before a tool opens a port. Opening the ESP32's port can reset it; the tools keep DTR and RTS low.
- **Backup:** installing erases the stock firmware. Keep a full NAND backup of your own unit if you might ever want to go back. Project Phoenix's NAND layout never touches block 0, which holds the unit's identity (the MDP).

---

## 4. Wiring: UART (J1000)

J1000 is a 4-pin header near the edge of the board.

![J1000 UART wiring](docs/images/j1000-uart-diagram.png)

| J1000 pin | Board signal | USB-UART adapter | Notes |
|---|---|---|---|
| 1 | VCC (3.3 V) | **not connected** | Never connect the adapter's VCC |
| 2 | RX | **TX** | Adapter transmits into the board |
| 3 | TX | **RX** | Board transmits into the adapter |
| 4 | GND | **GND** | Common ground. Connect it first |

TX and RX cross over. There is no hardware flow control. Settings: **38400 baud, 8 data bits, no parity, 1 stop bit**. Don't change the baud rate.

> The pin names follow the community mapping, and both directions work on the author's board. Which end of the header is pin 1 has not been confirmed on every board revision: check with a meter (pin 4 to chassis ground, 0 Ω) before connecting.

To watch the console from Linux or WSL:

```sh
python3 -m serial.tools.miniterm /dev/ttyUSB0 38400
```

On Windows, use PuTTY or `python -m serial.tools.miniterm COM3 38400`. Power on the speaker and you should see the Rincon banner.

---

## 5. Wiring: JTAG / H-UDI (J1008) and the ESP32 probe

J1008 is an unpopulated 14-hole footprint. **Hole 1 is the square pad.** The seven signal holes have been checked for continuity to the SH7751R.

![J1008 wiring by jumper colour](docs/images/j1008-colour-diagram.png)

| J1008 hole | Signal | SH7751R pin | ESP32 GPIO | Direction (from the ESP32) |
|---|---|---|---|---|
| 1 | TCK | 2 | **GPIO18** | Output |
| 2 | GND | VSS | **GND** | Common ground. Connect it first |
| 3 | TRST | 199 | **GPIO22** | Output, held high. Required: the board holds TRST low when it is not driven |
| 4 | GND | VSS | GND (optional) | |
| 5 | TDO | 246 | **GPIO19** | Input |
| 6 | GND | VSS | GND (optional) | |
| 7 | ASEBRK / BRKACK | 245 | **GPIO25** | Input (pulsed open-drain by the firmware) |
| 8 | — | — | leave open | Not connected in the standard H-UDI-14 pinout |
| 9 | TMS | 1 | **GPIO21** | Output |
| 10 | GND | VSS | GND (optional) | |
| 11 | TDI | 5 | **GPIO23** | Output |
| 12 | GND | VSS | GND (optional) | |
| 13 | RESET | 198 | **GPIO34** | Input only. **Never drive** |
| 14 | GND | VSS | GND (optional) | |

![ESP32 DevKit pins for J1008](docs/images/esp32-j1008-pins.png)

| DevKit pin | J1008 hole | Signal |
|---|---|---|
| GPIO18 | 1 | TCK |
| GPIO22 | 3 | TRST |
| GPIO19 | 5 | TDO |
| GPIO25 | 7 | ASEBRK |
| GPIO21 | 9 | TMS |
| GPIO23 | 11 | TDI |
| GPIO34 | 13 | RESET (input) |
| GND | 2 | GND |

The ESP32's USB cable carries its console only, not JTAG. Leave the ESP32's 3.3 V and 5 V pins unconnected.

> Ground holes 4, 6, 10, 12 and 14 have not been continuity-checked on every board; hole 2 is enough. Measure resistance rather than trusting a continuity beep: the 15 kΩ resistors beside J1008 can fool it.

**Connect in this order:**

1. With everything unpowered, connect J1000: GND, then TX and RX.
2. Connect J1008: GND first, then the seven signal wires.
3. Plug both USB cables into the PC.
4. Start the UART console, then power on the speaker.

---

## 6. Flash the ESP32 probe

The probe firmware is in [`ZP100/esp32/`](ZP100/esp32/). It is for the **classic ESP32** (ESP32-D0WD, 2 MB flash or more).

```sh
pip install esptool pyserial
cd ZP100/esp32
python -m esptool --chip esp32 -p /dev/ttyUSB1 -b 460800 write_flash \
  --flash_mode dio --flash_freq 40m --flash_size 2MB \
  0x1000 bootloader.bin 0x8000 partition-table.bin 0x10000 zp100-hudi-esp32.bin
```

On Windows, use the ESP32's COM port instead, for example `-p COM8`. The offsets are also in `flash_args`.

**Check the wiring:** open the probe console at 115200 baud, power on the speaker and type:

```text
tap
bypass
hudi mon
```

| Command | Pass |
|---|---|
| `tap` | `tap ok` with IR capture `0xFFFFFFFD` |
| `bypass` | `bypass ok` |
| `hudi mon` | `boot_dr 0x42524b0c`: the CPU is halted in its debug monitor |

`hudi mon` halts the speaker. Power-cycle it before you use it normally again.

| Symptom | Likely cause |
|---|---|
| `IR capture 0xffffffff` | Nothing answered. Check ground, the TCK/TMS/TDI/TDO wires and that the speaker is powered |
| `IR capture 0x00000000` on every try | TRST (hole 3) is not connected. The board holds TRST low, which keeps the JTAG logic in reset |
| IR capture changes between tries, or `bypass` fails | A marginal lead, usually TDO. Replace the jumper rather than reseating it, and add a second ground |
| The speaker reboots on `tap`, or will not boot with J1008 attached | The probe pulses TRST, which on the ZP100 also resets the CPU. Flash the current `ZP100/esp32/` firmware: it holds TRST high and resets the JTAG logic with TMS only. Also check that TRST (hole 3) and RESET (hole 13) are not swapped |
| esptool stops with `No more data to read from the serial port` | The ESP32's USB serial link is dropping. Try `-b 115200`, another cable or USB port, or another ESP32 board |

Before an install, check that the speaker stays up through a `tap`, for example by leaving `ping` running against it.

---

## 7. Install or upgrade the firmware

A full install writes the kernel and root filesystem to NAND. The PC serves the files over HTTP. install0 is loaded into the speaker's RAM over JTAG, fetches the files over Ethernet, writes them and checks every page.

Use this procedure for a first install over the stock firmware, and once to move a speaker from an older Project Phoenix release (up to 2026.12.23-1810) to the A/B layout. After that, the whole firmware updates from the dashboard with no wiring ([§12](#12-firmware-updates-and-rollback)), and a single app from the **Apps** card ([§9](#9-updating-apps-over-the-air)).

### 7.1 Before you start

- The ESP32 probe passes the checks in [§6](#6-flash-the-esp32-probe), and the UART console shows the Rincon banner.
- The PC and the speaker are on the same wired network. You need a free static IP address on that network for the speaker during the install. The examples below use `192.168.1.60` for the speaker, `192.168.1.10` for the PC and `192.168.1.1` for the gateway.
- Allow inbound TCP port 8080 on the PC's firewall.
- **First install only:** back up your NAND. The first install erases the settings partition.
- **Upgrade from an older Project Phoenix release:** your settings (`/jffs`) and uploaded apps (`/apps`) are kept if you use `--keep-settings`. That works from the older single-copy layout to the A/B layout, and from A/B to A/B. Going back from A/B to the older layout erases them.
- **JTAG at power-on:** with the probe connected while the speaker powers on, the CPU is held in reset and the UART stays silent. Power the speaker on with the JTAG cable unplugged, wait for it to boot, then plug JTAG in.

### 7.2 Prepare the payload folder

Copy the release into a working folder, so the files in this repository stay unchanged:

```sh
git clone https://github.com/JustGav/ProjectPhoenix.git
cd ProjectPhoenix/ZP100
(cd images && sha256sum -c SHA256SUMS)
mkdir -p ~/zp100-payload
cp images/zp100-uart-kernel.bin images/zp100-uart-rootfs.bin ~/zp100-payload/
```

install0 has a small configuration block holding the PC's address and the speaker's static address. Patch a copy:

```sh
python3 tools/stage0-config.py patch firmware/install0.bin ~/install0-static.bin \
  --host-ip 192.168.1.10 --port 8080 \
  --static-ip 192.168.1.60 --netmask 255.255.255.0 --gateway 192.168.1.1
python3 tools/stage0-config.py show ~/install0-static.bin
```

### 7.3 Start the payload server

```sh
python3 tools/zp100-install-serve.py --payload ~/zp100-payload \
  --layout tools/zp100-layout.conf --profile stage3ab --port 8080
```

For an upgrade that keeps your settings and uploaded apps, add `--keep-settings`.

The server writes `manifest.txt` and `partition-plan.txt` into the payload folder, with each file's length and SHA-256. install0 refuses to write anything that doesn't match. Leave the server running.

### 7.4 Load and run install0

Keep the UART console open in one terminal. In another, load install0 over JTAG:

```sh
python3 tools/zp100-install0-boot.py \
  --jtag /dev/ttyUSB1 --uart /dev/ttyUSB0 --image ~/install0-static.bin
```

The script halts the CPU, sets up SDRAM, loads install0 at `0x8C800000`, starts it and follows its output on the UART until it finishes or refuses. It runs on Linux. On WSL, attach both USB adapters to WSL with `usbipd` first.

On the UART you will see install0 fetch the manifest, the partition plan, the kernel and the root filesystem, then erase, write and verify. It writes them to firmware copy 0 and clears copy 1, which the first update from the dashboard fills. **A full install takes about 18–19 minutes.** After the kernel's first blocks the console goes quiet for about two minutes while the rest is written and read back. That is normal: don't power off.

Done looks like:

```text
install0 ok
install0 done, power cycle the speaker
install0 halted
```

`install0 halted` always comes last; the line before it tells you what happened:

| Message | Meaning |
|---|---|
| `install0 retry N` | The payload server did not answer. install0 keeps asking every 5 s. Check the server, the firewall and the addresses |
| `install0 refused ...` | A check failed before anything was erased: manifest, sizes, checksums, bad-block list or partition plan. Fix the payload and run it again |
| `install0 config has no host` | install0.bin was not patched ([§7.2](#72-prepare-the-payload-folder)) |
| `install0 failed` / `... program failed` | A write or read-back failed after erasing. Run the install again. Don't leave the speaker like this |

### 7.5 After the install

1. Stop the payload server.
2. **Disconnect the JTAG lead from J1008 on the speaker.** With the probe attached, the speaker can be held in reset at power-on and never boot. Leave the UART lead on J1000 connected so you can watch the boot.
3. Keep the speaker's **Ethernet cable plugged in.** A freshly installed speaker has no Wi-Fi settings, so Ethernet is its only network until you set up Wi-Fi ([§8](#8-first-start-and-the-dashboard)).
4. Power-cycle the speaker and watch the UART console at 38400:

   ```text
   Section 0 is provisionally good, kernel on partition 0, generation 2
   Section 1 is provisionally good, kernel on partition 3, generation 1
   Attempting to boot kernel from partition 0
   ```

   The console then stays quiet for about two minutes while the kernel unpacks. That is normal. Then you will see:

   ```text
   udhcpc: lease of 192.168.1.61 obtained from 192.168.1.1
   ...
   Starting DSP: no DSP code at /jffs/firmware/zp100-dsp.bin
   ...
   sonos-zp100 login:
   ```

   The address in the `udhcpc: lease` line is the speaker's address. `no DSP code` is expected on a fresh install: see [§11](#11-the-dsp-firmware). The front LED goes solid when Linux is up.
5. Open `http://<speaker-address>/` in a browser.

If the console stops after `Attempting to boot kernel` for much longer than two minutes, check that the JTAG lead is off J1008, then power-cycle again.

---

## 8. First start and the dashboard

![Login](docs/images/login.png)

The default dashboard password is **`phoenix`**. Change it straight away in the **Credentials** card. Then:

| Card | Use |
|---|---|
| **Status** | Speaker name (shared by every player), the app update repository, player and Line In on/off switches and priority order, SendSpin pairing and low delay |
| **Audio & Amp** | Volume, mute, input, line-out, subwoofer, standby timer, amplifier and front-panel status |
| **DSP Profiles** | Bass, treble, loudness, five parametric EQ filters, Audio Processor (valve-amplifier tones, each also available with added valve-style harmonics), Destination speaker (B&W 683 S2, Monitor Audio Bronze 50 6G and Radius 90HD) and saved profiles. See the [DSP profiles guide](docs/dsp-profiles.md) |
| **DAC & DSP** | Cirrus DAC and TI DSP status |
| **Wi-Fi** | Scan for and join a network (ath5k) |
| **Credentials** | Dashboard password and the HTTP API key |
| **SSH Access** | Authorised keys for `root`, or generate a key pair |
| **Apps** | Installed app versions, update checks, uploads and reset to factory |

![Status card](docs/images/status-card.png)

### Front buttons

| Button | Use |
|---|---|
| **Volume up / down** | Changes the volume in steps of 5 |
| **Mute**, short press | Mutes or unmutes when you let go |
| **Mute**, held for 1.5 seconds | Switches the amplifier off or on. The LED turns white when it is off and orange when it is on. Switching it on also unmutes |

An amplifier that you switch off by hand, with the button, the dashboard or the API, stays off while the current music or Line In carries on, and through the next tracks. To bring it back, hold Mute again, switch it on from the dashboard, or start playing something after at least 10 seconds of silence. While it is off the DSP is stopped too, so the speaker does not share its Line In with Music Assistant.

### Set up Wi-Fi

Ethernet is required until Wi-Fi is configured. In the **Wi-Fi** card, scan, pick your network, enter its password and save. Once the speaker has a Wi-Fi address it switches its Ethernet off and runs on Wi-Fi only. Its address changes, so find the new one in your router, or open `http://<speaker-name>.local/`. You can unplug the Ethernet cable then.

If Wi-Fi fails, for example after a wrong password or when the network is out of range, the speaker turns Ethernet back on. Plug the cable back in to reach the dashboard and fix the Wi-Fi settings.

A fresh speaker is named `PP` plus six random digits until you change it. Chromecast, AirPlay and Sonos start switched off. Turning Chromecast or AirPlay on for the first time generates its encryption keys. This takes several minutes, and the speaker is slow until it finishes. The keys are kept, so this happens only once.

---

## 9. Updating apps over the air

Each app can be updated by itself, without reflashing. App updates go to a separate read-write partition (`/apps`). The read-only root filesystem keeps the factory copy of every app, so you can always go back.

![Apps card with updates available](docs/images/apps-card-updates.png)

1. In the **Apps** card, press **Check for Updates**. The speaker downloads `ZP100/apps/index.txt` from the repository set in the Status card (this one, by default) and compares versions. A green **New** badge marks each app with a newer build.
2. Press **Update** on an app. The speaker then:
   - downloads the binary over HTTPS and checks its size and SHA-256 against the index;
   - stops the app, installs the new binary and starts it again;
   - checks the app is still running a few seconds later. If it isn't, the previous version is put back automatically.
3. **Factory** puts an app back to the version built into the firmware.
4. **Upload** installs an SH-4 binary from your computer instead, for testing your own builds.

Versions look like `0.10.0+e634a19a`: the package version, then the first 8 hex digits of the binary's SHA-256.

**Notes**

- The speaker must have the right time to check the repository's HTTPS certificate. It gets the time by NTP at boot. If a check says *the clock is not set yet*, wait a minute and try again.
- Apps link against libraries in the firmware image. `index.txt` names the firmware release the apps were built with. If it differs from the speaker's, the dashboard says so. An app that then fails to start is rolled back.
- Updates need the speaker to have the APPS partition, which comes with the layout installed in [§7](#7-install-or-upgrade-the-firmware).

---

## 10. Using your own repository

The **App updates from** box in the Status card sets where both app and firmware updates come from. It accepts:

| Form | Example | Fetches from |
|---|---|---|
| `owner/repo` | `JustGav/ProjectPhoenix` (the default) | `https://raw.githubusercontent.com/owner/repo/main/ZP100/apps/` |
| `owner/repo@branch` | `someone/ProjectPhoenix@testing` | the same, on that branch |
| `https://…` | `https://example.com/phoenix/ZP100` | your own HTTPS server (the folder that contains `apps/` and `images/`) |

**Save Repo** stores it on the speaker. **Use Default** goes back to this repository. Only HTTPS is accepted, and the server's certificate must be signed by a public CA.

The index format:

```text
format=1
image=2026.12.23-1342
# NAME VERSION SHA256 SIZE PATH   (PATH relative to ZP100/apps/)
zp100-sendspin 0.10.0+e634a19a e634a19a...f9ffca86a 592132 bin/zp100-sendspin
```

A fork that publishes its own builds needs `ZP100/apps/` for app updates and `ZP100/images/` for firmware updates. `images/release.txt` must name a newer release than the speaker runs, and `images/SHA256SUMS` must list both image files.

---

## 11. The DSP firmware

The ZP100's TI TMS320VC5402 DSP runs a program and volume tables written by Sonos. They are **not** in this repository and never will be. Each owner extracts them from their own unit's stock firmware backup:

```sh
python3 ZP100/tools/zp100-dsp-extract.py audiodev.o zp100-dsp.bin
ZP100/tools/zp100-dsp-install.sh --dsp zp100-dsp.bin --forget-host <speaker-address>
```

`audiodev.o` is `/modules/audiodev.o` from the stock root filesystem in your NAND backup. Keep `zp100-dsp.bin` somewhere safe on your own machine; you need it after every full install, because install0 erases `/jffs`.

`zp100-dsp-install.sh` copies the file to the speaker over SSH and starts the DSP. Run it right after the first boot of an install: it waits until SSH lets it in, so add your public key in the dashboard's **SSH Access** card while it waits (`--key` picks the private key if it isn't ssh's default). It checks the file's header and length before copying, copies only if the speaker's copy differs, and ends with `DSP running`. `--forget-host` drops the speaker's old host key, which every full install replaces. Firmware updates from the dashboard keep `/jffs`, so they don't need it.

`Starting DSP: OK` on the console also means it worked. While something plays, the DAC & DSP card shows the DSP as Running. When nothing plays, the amplifier goes into standby and the DSP stops with it. It boots again as soon as something plays, with your volume, bass and treble. Without the file, the speaker boots normally but stays silent.

Once the DSP is running, the [DSP profiles guide](docs/dsp-profiles.md) explains how to shape the sound: valve-amplifier tones, valve warmth, speaker corrections and the parametric EQ.

---

## 12. Firmware updates and rollback

The NAND holds two copies of the firmware (kernel and root filesystem). The speaker runs one; an update is written to the other while the speaker keeps playing, so the running copy is never touched. Settings and apps live outside both copies and are kept.

In the **Firmware** card:

1. **Check for Updates** reads `ZP100/images/release.txt` from the repository set in the Status card ([§10](#10-using-your-own-repository)).
2. **Install & Reboot** appears when the repository has a newer release. The speaker downloads both images over HTTPS, checks them against `SHA256SUMS`, writes the other copy (about a minute), marks it as the newer one and reboots into it.
3. The new firmware boots **on trial**. Once it has run for 3 minutes with its web server and `zp100d` up, it is kept. If it reboots three times without getting there, the speaker goes back to the previous copy by itself.
4. **Boot Previous** switches back to the other copy at any time and reboots. Nothing is rewritten, so you can switch back again.

The card also shows the release in each copy. If it says the layout has no second section, the speaker still has the older single-copy layout: install once more with install0 ([§7](#7-install-or-upgrade-the-firmware)).

The automatic fall-back needs the new kernel to reach Linux. A kernel that never starts can't count its boots; reinstall with install0 in that case. Updates, the trial and **Boot Previous** have been tested on a speaker; the automatic fall-back after three failed boots has been tested in the emulator only.

---

## 13. NAND layout

32 MiB NAND, 2048 logical blocks of 16 KiB. Physical block 123 is bad on the reference unit. Bad blocks are skipped, so the physical blocks are one higher above block 123.

| Partition | Logical blocks | Size | Contents |
|---|---|---|---|
| MDP / table | 0–1 | 32 KiB | Unit identity (never erased) and the partition table |
| KERNEL0 | 2–97 | 1.5 MiB | Linux 6.6 zImage, firmware copy 0 (boot section 0) |
| ROOT0 | 98–481 | 6 MiB | SquashFS root filesystem, read-only, copy 0 |
| JFFS | 482–609 | 2 MiB | Settings, keys, Wi-Fi, DSP firmware (`/jffs`) |
| Unused | 610–613 | 64 KiB | Was RECOVERY in releases up to 2026.12.23-1810 |
| APPS | 614–1125 | 8 MiB | Updated apps and firmware update log (`/apps`) |
| KERNEL1 | 1126–1221 | 1.5 MiB | Linux zImage, firmware copy 1 (boot section 1) |
| ROOT1 | 1222–1605 | 6 MiB | SquashFS root filesystem, copy 1 |
| Spare | 1606–2047 | 6.9 MiB | Unused, and the bad-block budget |

The bootloader starts the copy with the higher generation number. install0 writes copy 0 at generation 2; each update or **Boot Previous** gives the chosen copy the next number.

---

## 14. Source code and licences

The firmware image contains open-source software, including the Linux kernel and BusyBox (GPL-2.0), musl, mbedTLS (Apache-2.0), dropbear, wpa_supplicant and sendspin-cpp (Apache-2.0). [`ZP100/source/`](ZP100/source/) holds what is needed to rebuild it:

- the Buildroot external tree used for the build: board files, kernel patches, root filesystem overlay and the source of the Project Phoenix apps;
- the kernel and BusyBox configurations;
- `VERSIONS.txt`, listing the Buildroot release and every package version.

Upstream sources are available from [buildroot.org](https://buildroot.org/downloads/) and from each project's release archives.

The ESP32 probe firmware is built with ESP-IDF (Apache-2.0).

The Android TV app's open-source libraries are listed in [`AndroidTV/LICENSES.txt`](AndroidTV/LICENSES.txt).

The projects that the Home Assistant app is built from are listed in [`HomeAssistant/penny/LICENSES.txt`](HomeAssistant/penny/LICENSES.txt).

The DSP program and tables belong to Sonos and are not distributed here (see [§11](#11-the-dsp-firmware)). No Sonos or Apple keys or certificates are included: Chromecast and AirPlay keys are generated on each speaker.
