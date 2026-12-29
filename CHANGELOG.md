# Changelog

Releases of Project Phoenix for the Sonos ZP100. A release is named after its build time in UTC (`YYYY.MM.DD-HHMM`). That is the `release=` line in `ZP100/images/release.txt`, and the speaker shows it on the dashboard.

From 2026.12.24-1023 on, a speaker on the A/B layout updates its whole firmware from the dashboard's **Firmware** card ([README §12](README.md#12-firmware-updates-and-rollback)). Older releases need a full install with install0 ([README §7](README.md#7-install-or-upgrade-the-firmware)). App changes alone can also be installed over the air from the **Apps** card ([README §9](README.md#9-updating-apps-over-the-air)).

## 2026.12.29-1752

**Hold Mute to switch the amplifier off or on, and valve warmth for three more amplifiers.** Update from the dashboard's **Firmware** card. Updating `zp100d` alone from the **Apps** card gives you the Mute button change but not the new warmth choices.

- **Hold Mute for 1.5 seconds** to switch the amplifier off or on. The front LED turns white for off and orange for on. Switching it on also unmutes. A short press still mutes, but now when you let go.
- **Off stays off.** An amplifier switched off by hand stays off through the current music, the next tracks and Line In. It comes back when you hold Mute again, switch it on from the dashboard, or start playing something after at least 10 seconds of silence. The amplifier switch in the dashboard and the API now works the same way. Before, the amplifier came straight back on if something was playing.
- **What stops with it.** The DSP stops with the amplifier, so a speaker sharing its Line In with Music Assistant stops sending it. A Chromecast or Sonos track that is playing will probably stop too; this was not tested.
- **Valve warmth** is now also available for the **Quad II**, **Marantz Model 8B** and **Dynaco Stereo 70** in the **DSP Profiles** card, each with its own mix of 2nd and 3rd harmonics. The [DSP profiles guide](docs/dsp-profiles.md) has the amounts and what they are based on. As with the MC275, they are exaggerated so that they can be heard. Your current choice does not change until you pick another.
- **API.** `/cgi-bin/api/dsp/processor` also accepts `quad2w`, `marantz8bw` and `st70w`.
- The Mute button was tested on one speaker with SendSpin. Line In, Chromecast, AirPlay and Sonos were not tested with it.

## 2026.12.29-1606

**A valve warmth choice in the Audio Processor.** Update from the dashboard's **Firmware** card. The DSP driver changed as well as `zp100d` and the dashboard, so updating `zp100d` alone from the **Apps** card is not enough.

- **McIntosh MC275 + valve warmth** is a new Audio Processor choice in the **DSP Profiles** card. It has the same tone as McIntosh MC275 and also adds 2nd and 3rd harmonics, more on loud passages and in the deep bass. It applies to everything the speaker plays. Your current choice does not change until you pick it, and the other choices still change the tone only.
- **What it is not.** The harmonics are exaggerated so that they can be heard: up to about 2.5%, where a real MC275 stays below 0.1%. It is not a measurement or a model of one, and it has no connection to the manufacturer.
- **CPU.** It adds about 5 to 7 points of CPU use, measured with Line In playing. It was not measured with SendSpin.
- **API.** `/cgi-bin/api/dsp/processor` accepts `mc275w`.
- Tested on one speaker with Line In: no underruns, timeouts or lost audio in the runs measured. Line In skipped some audio in the first minutes after a reboot, before warmth was turned on, and then stopped.

## 2026.12.24-2008

**A low-delay switch for live sources such as a TV, and steadier SendSpin playback.** Update from the dashboard's **Firmware** card. Updating the SendSpin app alone gives you the steadier playback but not the switch.

- **Low delay.** The **Status** card has a new switch, **SendSpin: low delay**. When it is on, the speaker asks the server to keep 150 ms of audio in hand instead of 500 ms, so live sources play sooner. It starts off. Weak Wi-Fi may cause dropouts with it on; if so, turn it off. Changing it restarts SendSpin, so a playing stream stops. In a group, turn it on for every speaker: one with the longer buffer may hold the others back.
- **What it does not change.** Music Assistant keeps its own buffer of about 500 ms for live sources, so the speaker still plays behind the TV.
- **Steadier playback.** The player misjudged its position by up to 13 ms and skipped to catch up, several times in 20 seconds in some checks with a TV as the source. This is fixed with low delay on or off.
- **Line In in a group.** A speaker sharing its line-in while also in the group playing it lost its connection every 13 to 17 seconds, heard as dropouts on the whole group. It now stays connected.
- **API.** `/cgi-bin/api/sendspin` has a `lowdelay` field, and saving through the API no longer turns pairing off.
- Tested on one speaker with a TV box as the source and low delay on: no skips or dropouts in about 45 seconds once playback had settled. Low delay was not tested with groups or weak Wi-Fi, and the delay itself was not measured.

## 2026.12.24-1645

**Line In works, with a fast path to the speaker and sharing to Music Assistant.** Update from the dashboard's **Firmware** card. The DSP driver changed, so updating the apps alone is not enough.

- **Line In plays.** Before this release, choosing Line In played nothing: the DSP driver discarded the audio. It now captures the RCA line input.
- **Low delay.** The line-in goes straight from the input to the speaker inside the driver, without passing through any app. About 3 to 15 ms of audio waits to be played, on top of the DSP's own processing.
- **Line In switch.** The Line In row of the **Status** card's player list has an on/off switch like the other players. On: the speaker plays the line-in whenever something is plugged in, following the priority order, and other sources wait. Off: the line-in is ignored. The setting is kept across restarts, and the **Input** selector on the Audio & Amp card is the same setting. It starts off.
- **Share it with Music Assistant.** While Line In is on, the SendSpin player also offers the line-in as a SendSpin source. Enable Music Assistant's **Sendspin Source** plugin and the speaker's line-in appears as a live input that any player or group can play. Other speakers play it later than this speaker's own fast path, because Music Assistant buffers to keep its players in step.
- **Standby.** A speaker sending its line-in to Music Assistant stays awake, even when it is not playing anything itself.
- Tested on one speaker with music on the line-in: clean by ear through the fast path and on a second speaker through Music Assistant. The line-in arrives at 44.1 kHz with no gaps. The SendSpin app uses about 44% of the CPU while it sends the line-in.

## 2026.12.24-1534

**Music Assistant follows a speaker that changes address.** Update from the dashboard's **Firmware** card. Only the startup scripts changed; the apps are the same as 1436.

- **Address changes.** When a speaker moved from Ethernet to Wi-Fi, for example during set-up, Music Assistant kept looking for it at the old address until the speaker was rebooted. The speaker now announces its SendSpin player again as soon as it gets a different address.
- **Lost connections.** The speaker checks its connection every 20 seconds. While no server is connected it keeps announcing itself, at least every 5 minutes. In 1436 it stopped after the first connection.
- Tested on one speaker, once each and with nothing playing: Music Assistant reconnected about 40 seconds after a move between Ethernet and Wi-Fi in either direction, within 10 seconds of a 45-second outage ending, and after a reboot.

## 2026.12.24-1436

**Audio Processor and Destination in the DSP card, and a fix for SendSpin after a reboot.** Update from the dashboard's **Firmware** card. The DSP driver, the dashboard and the startup scripts changed as well as `zp100d`, so updating `zp100d` alone from the **Apps** card is not enough.

- **Destination** is the speaker you are driving: B&W 683 S2, Monitor Audio Bronze 50 6G or Monitor Audio Radius 90HD. These were presets in 1348. If one of them was selected, it becomes your Destination, and the presets no longer include them.
- **Audio Processor** adds a tone inspired by a classic valve amplifier: McIntosh MC275, Quad II, Marantz Model 8B or Dynaco Stereo 70, or Flat for none. These are small bass and treble changes based on published figures. They don't model distortion or how an amplifier interacts with a speaker, they aren't measurements, and they have no connection to the manufacturers.
- **Ten filters instead of five.** Destination and Audio Processor have their own filters, so your five parametric filters stay free. The card shows how many are in use and draws the combined response.
- **SendSpin after a reboot.** Music Assistant sometimes didn't reconnect to a speaker after it restarted. The speaker announced itself a few seconds before its player was ready. It now waits for the player, and repeats the announcement for about 10 minutes while nothing is connected.
- **API:** `/cgi-bin/api/dsp/processor` and `/cgi-bin/api/dsp/dest`.
- Tested on one speaker: the update was kept, Music Assistant reconnected after three reboots out of three, and ten filters ran in real time with a silent signal. The new tones have not been compared by ear, and the original reconnect failure was not reproduced, so tell us if it still happens.

## 2026.12.24-1348

**Parametric EQ and three speaker presets.** Update from the dashboard's **Firmware** card. The dashboard and the DSP settings page changed as well as `zp100d`, so updating `zp100d` alone from the **Apps** card is not enough. Includes the 1330 updater fix.

- **Five parametric filters** replace the five fixed EQ bands. Each has a frequency (50–16000 Hz), a gain (±15 dB) and a Q (0.3–10), and the DSP card draws the combined response. Very low frequencies snap to the nearest centre the DSP can produce exactly.
- **Speaker presets** for the B&W 683 S2, Monitor Audio Bronze 50 6G and Monitor Audio Radius 90HD, next to Flat, Bass Boost, Vocal, Night and Loudness. They are based on published specifications, reviews and owner reports, not on our own measurements, so treat them as a starting point.
- **Older profiles keep working.** Saved settings from the five-band EQ are converted on load and sound the same.
- **API:** `/cgi-bin/api/dsp/peq1` … `peq5` (`freq:gain:q`) replace `eq60` … `eq12k`.
- Tested on a speaker: the update installed into the second copy and was kept, and each preset loads with all its filters running in the DSP.

## 2026.12.24-1330

**Firmware updates on speakers with a bad NAND block.** Update from the dashboard's **Firmware** card. Only the firmware updater (`zp100-ota`) changed; the apps are the same as 1023.

- On a speaker whose NAND has a bad block, the updater looked for the second firmware copy one block away from where it really is. Every update failed with an error before writing anything, so no speaker was harmed, but such speakers could not update or use **Boot Previous**. The updater now takes each partition's position from the kernel, which already skips bad blocks.
- If the speaker's partitions don't match what the updater expects, it now stops and says so instead of failing without a message.
- **Speakers with a bad block that run 2026.12.24-1023 can't install this update from the dashboard,** because the faulty updater in 1023 is the one that would write it. Reinstall them once with install0 ([README §7](README.md#7-install-or-upgrade-the-firmware)). Speakers without bad blocks update from 1023 normally.
- Tested on a speaker with a bad block: the second copy was written and read back exactly, the bootloader started it, and the trial kept it.

## 2026.12.24-1023

**Firmware updates over the air, with rollback.** Install this release once with install0, using `--profile stage3ab` (add `--keep-settings` to keep your settings and apps). Every later release then installs from the dashboard.

- **A/B layout.** The NAND now holds two copies of the firmware. An update is written to the copy that isn't running, then the speaker reboots into it. The RECOVERY partition is gone; the second copy takes over its job.
- **Firmware card.** Check for Updates, Install & Reboot, and Boot Previous. It shows the release in each copy. Updates come from the same repository as app updates (`ZP100/images/`) and are checked against `SHA256SUMS` before anything is written.
- **Trial boots.** A new release is kept after 3 minutes with the web server and `zp100d` running. After three boots that never get there, the speaker goes back to the previous copy by itself.
- **Apps update themselves at start-up** (new switch in the Apps card, on by default). An uploaded app older than the running firmware is dropped.
- **SendSpin pairing:** a pairing code on the SendSpin card, refreshed for each attempt, and **Forget** to drop paired controllers.
- **install0 works on a speaker that can't boot.** It used to hang on the first PCI read when started from a cold board; it now talks to the Ethernet chip first.
- **Less CPU:** the players no longer write logs. The resampler used by Chromecast, AirPlay and Sonos was replaced.
- Tested on a speaker: install, update into the second copy, trial kept, and Boot Previous.

## 2026.12.23-1810

**The 5-band EQ now changes the sound.** Install this image. The DSP driver and the dashboard changed as well as `zp100d`, so updating `zp100d` alone from the **Apps** card is not enough.

- **Band EQ in the DSP.** The stock DSP program has no band EQ, so the driver adds a small routine of its own after the DSP's bass, treble and loudness stages. Each band (60 Hz, 250 Hz, 1 kHz, 4 kHz, 12 kHz) is a peaking filter on both channels. A band set to 0 is switched off. The driver applies the routine only if the speaker's DSP code is the expected stock code; otherwise the DSP runs unchanged without EQ. `/proc/driver/audio/dsp` shows `eq=installed` and the number of active filters.
- **Each EQ step is 1.5 dB**, so the ends of a slider are +15 dB and −15 dB. The settings are kept while the DSP is in standby.
- **The EQ sliders apply when you let go of them**, like bass and treble. Before, they only changed the number on screen and were never saved.
- Strong boosts can clip at high volume: unlike bass and treble, the EQ is not limited near full volume. Cutting the other bands gives a cleaner result than a big boost.

## 2026.12.23-1732

Update the `zp100d` app from the dashboard's **Apps** card, or install this image. Only `zp100d` changed, and it includes the 1723 volume fix.

- **The front LED shows the amplifier's state:** solid white while the amp is in standby, solid orange while it is on. Before, it stayed orange all the time.

## 2026.12.23-1723

**Fixes a speaker that is far too quiet.** Update the `zp100d` app from the dashboard's **Apps** card, or install this image. Only `zp100d` changed.

- The ZP100's Cirrus DAC starts with its outputs turned down by 40 dB, and only the host turns them back up. Earlier releases never did, so every player was 40 dB quiet at any volume. `zp100d` now sets the DAC to 0 dB at start-up and after every standby, and does the volume in the DSP as before.
- **Turn the volume down before you play anything after updating.** The same volume setting is now about 40 dB louder than before.

## 2026.12.23-1659

Dashboard only. The kernel, the apps and install0 are the same as in 1536.

- **DSP standby is no longer shown as a fault.** When nothing plays, the amplifier goes into standby and the DSP stops with it, then boots again as soon as something plays. The **DAC & DSP** card used to show this as red "Not loaded" and "Not booted". It now shows **Standby**. Real faults, such as missing or bad DSP firmware, still show red.
- `/cgi-bin/status` reports the DSP firmware state as `audio_hw.dsp_fw_state` (`loaded`, `stopped`, `missing`, and so on).

## 2026.12.23-1536

- **Wi-Fi first.** Once Wi-Fi has an address, the speaker switches Ethernet off and runs on Wi-Fi only. If Wi-Fi fails, for example after a wrong password, Ethernet comes back on. Ethernet is needed until Wi-Fi is set up.
- **Bass, treble and loudness now change the sound.** Before, they were saved but never reached the DSP. They are applied as soon as you save them, and kept while the DSP is in standby.
- **Chromecast works with Music Assistant and Home Assistant together.** The receiver now holds up to 4 sender connections at once, so the two no longer knock each other off. A new sender never closes the one that is playing. Music Assistant's own receiver app is accepted.
- An Ethernet start-up race (the DHCP client bringing the link back up) is fixed.
- README: after install0, disconnect the JTAG lead and let the speaker boot with the UART attached; what a good first boot looks like; Wi-Fi set-up; copying the DSP firmware after every full install.

## Tools and probe (2026-12-23)

No new image.

- **ESP32 probe firmware:** holds TRST high and resets the JTAG logic with TMS only. On the ZP100, TRST also resets the CPU, so the old firmware rebooted a running speaker.
- **`zp100-install0-boot.py`:** retries the TAP check and SDRAM set-up, copes with a monitor that is not ready yet, and keeps the serial ports' DTR/RTS low from the moment it opens them.
- README: TRST is required; troubleshooting for constant IR captures, loose leads and reboots on `tap`.

## 2026.12.23-1216

First public release.

- Linux 6.6 kernel and SquashFS root filesystem for install0, in the stage3 NAND layout with APPS and RECOVERY partitions.
- Players: SendSpin, Chromecast, AirPlay and Sonos S1, plus `zp100d` for the amplifier, volume, front panel and DSP. Chromecast, AirPlay and Sonos start switched off.
- Web dashboard: speaker name, players, audio and amplifier, DSP profiles, DAC and DSP status, Wi-Fi, credentials, SSH keys and app updates.
- Over-the-air app updates from this repository (`ZP100/apps/index.txt`).
- install0 NAND installer, which is also the RECOVERY image.
- ESP32 H-UDI (JTAG) probe firmware, the payload server and install tools.
- GPL source: Buildroot external tree, kernel patches and configurations.
