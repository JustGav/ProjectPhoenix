# Penny

Part of Project Phoenix. An Android app for talking to Penny, the assistant in the Penny Home
Assistant app. There is no chat to read: just a glowing mesh ball that listens and answers in her voice.

Needs Android 13 or later. Tested on one phone, a Pixel 10 Pro XL.

**Version 0.4.0** · [`penny-voice.apk`](penny-voice.apk) · checksum in [`SHA256SUMS`](SHA256SUMS)

## What you need

- The [Penny app](../penny/README.md) running in Home Assistant, and an account for its chat page.
- Android 13 or later, with speech recognition such as the Google app's.

## Install

1. Open `penny-voice.apk` on the phone, and allow your browser or file manager to install apps when
   Android asks. It is not in the Play Store, so Android may warn about it.
2. Open **Penny** and allow the microphone.
3. In the settings, enter the address, and the email address and password of your chat account. Press
   **Save and test**.

The app can do in your home whatever your chat account can, for anyone who holds the unlocked phone.

## Use

- Opening the app starts it listening. After each answer it listens again, until you say nothing.
- **Tap the ball** to talk, to stop it listening, to give up on an answer, or to interrupt her.
- "Never mind" and "goodbye" end the conversation.
- Giving up on an answer does not undo it: Penny may still finish what she started.

- **"Who's at the front door?"** shows what the door cameras see above the ball, while she tells you.
  Tap a picture to fill the screen. They go away with your next question, or when you leave the app.

| Ball | Meaning |
| --- | --- |
| Dim blue and violet, slow | Resting |
| Bright cyan and pink, ripples with your voice | Listening |
| Violet, spinning | Thinking |
| Bright blue and pink, ripples with her voice | Speaking |
| Red | Something is wrong. She says what |

## Settings

Open them with the icon at the top right.

- **Internal address**: used at home, such as `http://homeassistant.local:3210` or the IP address.
- **External address**: used when the internal one does not answer. It must be `https`, unless it is a VPN
  address, as the password goes there. It has to lead to Penny's chat page (port 3210), not to Home Assistant.
- **Username** and **Password**: the email address and password for Penny's chat page. Use your own
  account, as she keeps personal memories by account.

**Save and test** tries both addresses and signs in. The password is encrypted on the phone.

## Penny speaks first

Turn on **Let Penny start conversations** in the settings, and allow notifications and running in the
background. When she has something to tell you, such as the washing machine you asked about or the weather
in the morning, a notification appears. Tap it: she says it, and listens to your reply. If the app is already
open and quiet, she just speaks. **Try it** has her say hello after a few seconds.

- Needs the Penny app for Home Assistant, version 0.22.0 or later.
- Away from home it only works with an external address. Otherwise Home Assistant's own app is told, if it is
  set up under **Phones** there.
- The app keeps one connection open for this, and Android shows a small silent notification while it does. It
  uses a key made for this phone, so your password is not sent for it.

## Good to know

- The phone turns your speech into text itself where it can, or else with Google's speech service.
- If Penny's voice cannot be fetched, the phone's own voice reads the answer.
- These conversations are not listed in the chat page's history.
- A request is never sent twice by itself after a lost connection, as it may have been carried out.
