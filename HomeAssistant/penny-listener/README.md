# Hey Penny

Talk to [Penny](../penny/README.md) from a Windows PC. This program sits beside the clock and waits for
"Hey Penny". It sends what you say next to Penny and speaks her answer. If she asks something back, she
listens for your reply without needing her name.

**Your speech becomes text on this PC.** Sound is never sent or kept, only the words after her name.

## What you need

- The Penny app, version 0.20.9 or later, running in Home Assistant.
- 64-bit Windows on an Intel or AMD processor, with a microphone.
- [Python](https://www.python.org/downloads/) 3.12 to 3.15.
- About 1 GB of free disk space, and 1 GB of memory while it runs.

It understands English only, and its name for waking up is always "Hey Penny", whatever you call the
assistant.

## Install

1. Download this repository (**Code > Download ZIP** on GitHub), and copy the folder
   `HomeAssistant/penny-listener` to where you want to keep it.
2. Run `Install.cmd`. It fetches its Python parts and about 700 MB of speech models. Everything stays in
   that folder.
3. Run `Hey Penny.cmd`. A picture appears beside the clock.
4. Right-click the picture and choose **Copy pairing code**.
5. In Home Assistant, open **Penny** in the sidebar. Under **Listeners**, open **Pair a PC**, name the PC,
   paste the code and choose who will be speaking. You are in that list once you have chatted with her.

Windows may warn about files from the internet. They are plain text, so you can read them first.

**Whoever speaks to this PC is treated as the person you chose**, and can control your home as they can.

## Use

| Picture | Meaning |
| --- | --- |
| Green | Waiting for "Hey Penny" |
| Blue | Listening |
| Orange | Thinking or speaking |
| Grey | Paused, starting, or without a microphone |

Click the picture to talk without saying the name. Right-click it to stop her talking, pause, start with
Windows, or quit.

## Settings

Right-click the picture and choose **Open settings**. Quit and start the program again after a change.

- `address`: where Penny is, port 3211. Use Home Assistant's IP address if `homeassistant.local` does not work.
- `microphone`: part of the microphone's name. Leave it empty for the one Windows uses.
- `words`: names to favour when it is unsure, such as `["YouTube", "Fleetwood Mac"]`.
- `token`: what pairs this PC with Penny. Keep it to yourself.

If something does not work, look in `penny.log`. To remove the program, turn off **Start with Windows**,
quit it, delete the folder, and remove the PC on Penny's page.

The models and Python parts it uses are listed in [LICENSES.txt](LICENSES.txt).
