# SendSpin TV Source

An Android TV app that sends whatever your TV box is playing to your SendSpin speakers. It appears in
Music Assistant as a live input that any player or group can play.

**Version 0.3.0** · [`sendspin-tv-source.apk`](sendspin-tv-source.apk) · checksum in [`SHA256SUMS`](SHA256SUMS)

## What you need

- An Android TV or Google TV box with **Android 10 or later** and an ARM processor. Tested on one box:
  a Xiaomi Mi Box (MiTV-AFKR0) with Android 11.
- Music Assistant with the **Sendspin Source** plugin enabled, on the same network as the box.

## Install

Use either way.

**From a computer**, with [adb](https://developer.android.com/tools/adb):

1. On the box, open **Settings > Device Preferences > About** and press **Build** seven times. This
   turns on developer options. Menu names vary between boxes.
2. In **Developer options**, turn on **USB debugging** (or **Network debugging**).
3. Find the box's IP address in its network settings, then run:

   ```sh
   adb connect <box-ip>:5555
   adb install -r sendspin-tv-source.apk
   ```

4. Accept the debugging prompt on the TV. If the install failed because of it, run it again.
5. Turn debugging off again when you have finished.

**On the box itself:** copy the APK to a USB stick, open it with a file manager app, and allow that
app to install unknown apps when Android asks.

## Set up

1. Open **SendSpin TV Source** and press **Start sharing**.
2. Allow audio recording and capture when Android asks. The app uses these to read the sound of other
   apps. It does not use a microphone, and it uses the picture only if you turn on
   [**Share live picture**](#live-picture).
3. In Music Assistant, open the settings of the new entry, named after your box with "audio" at the
   end, and start pairing. A six-digit code appears on the TV; type it into Music Assistant.
4. Play something on the box. In Music Assistant, choose that input on a player or group.

You can leave the app; sharing carries on in the background. **Stop sharing** ends it.

## Settings

| Setting | What it does |
|---|---|
| **Start automatically** | Starts sharing when the box turns on. Android asks for "Display over other apps" for this app; the setting opens that screen. |
| **Allow pairing** | Lets a new server pair with a code. Off: servers already paired keep working. Changing it stops a stream that is playing. |
| **Allow unpaired servers** | Lets any SendSpin server on your network listen without pairing. Off by default. |
| **Share live picture** | Serves a small live copy of the screen to your network. Off by default. See [Live picture](#live-picture). |
| **Forget paired servers** | Removes every pairing. Each server must pair again. |

Autostart after a restart of the box has not been tested yet.

### Start without Android asking each time

Android asks for permission every time sharing starts, including at each boot with **Start
automatically** on. To allow it once and for all, run this from a computer:

```sh
adb shell appops set io.github.sendspintv PROJECT_MEDIA allow
```

The app can then capture the box's sound, and technically its screen, without asking. To undo it, use
`default` instead of `allow`, or uninstall the app.

## Live picture

**Share live picture** lets a dashboard, or lights that follow the screen, see a small copy of what is on
the TV: 320x180, about 12 frames a second. When it is on, the setting shows an address such as
`http://<box-ip>:8929/<key>/live.mjpg`. For a single picture, use `still.jpg` in place of `live.mjpg`.

In Home Assistant, add the **MJPEG IP Camera** integration and enter both addresses. Give the box a fixed
IP address in your router, or the camera stops working when it changes.

- It works only while audio sharing is on, and the screen is captured only while something is watching.
- Anyone on your local network who has the address can see the screen. The key in it is random, but the
  picture is not encrypted.
- Protected video is black. So is video that an app sends straight to the TV hardware: on the Xiaomi box
  tested, that includes the YouTube app.

## Limits

- Apps can refuse capture. They are sent as silence.
- Dolby and DTS passthrough is not captured. Set the playing app or the box to stereo or PCM.
- The TV plays its own sound slightly before the speakers. Mute the TV if you can hear both.

## If something is wrong

- **The box does not appear in Music Assistant:** check that both are on the same network, that the
  box's clock is right, and that a VPN on the box is not blocking the local network.
- **A Project Phoenix ZP100 is silent:** turn **Line In** off on its **Status** card. While it is on
  and something is plugged in, the speaker plays that and ignores other audio.
- **Silence everywhere:** open the app and look at **Captured level** while something plays. "No audio
  playing right now" means the playing app refuses capture or sends passthrough.

## Updating

Press **Stop sharing** first, then install the new APK over the old one. Pairing and settings are kept.
If **Start automatically** stops working after an update, allow "Display over other apps" again.

## Licences

The app contains sendspin-cpp and micro-flac (Apache-2.0), ArduinoJson and noise-c (MIT), IXWebSocket
(BSD-3-Clause) and LLVM libc++ (Apache-2.0 with LLVM exceptions). Their licences are in
[`LICENSES.txt`](LICENSES.txt).
