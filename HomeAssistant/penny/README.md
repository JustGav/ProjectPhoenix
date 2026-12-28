# Penny

A Home Assistant app: an assistant you chat with. It remembers facts about your home, controls Home
Assistant, and practises at night to get better at what you ask, without touching anything in your home.

It joins together [OpenJarvis](https://github.com/open-jarvis/OpenJarvis),
[Harness²](https://github.com/google-research/harness2),
[Open WebUI](https://github.com/open-webui/open-webui) and
[ha-mcp](https://github.com/homeassistant-ai/ha-mcp). The language models run at
[OpenRouter](https://openrouter.ai), which charges for them.

**Talk to her as well:** [Hey Penny](../penny-listener/README.md) listens on a Windows PC, and the
[Android app](../penny-android/README.md) does so on a phone. Both need this app.

## What you need

- Home Assistant OS or Supervised, as other installs have no apps. Tested on 2026.12.
- A 64-bit Intel or AMD machine. 64-bit ARM, such as a Raspberry Pi, is offered but has not been tested.
- About 6 GB of free disk space. The app itself takes about 3 GB.
- An OpenRouter account with an API key and some credit.

## Install

1. In Home Assistant, open **Settings > Apps > App store**, then **Repositories** in the menu at the top right.
2. Add `https://github.com/JustGav/ProjectPhoenix`.
3. Find **Penny** in the store and press **Install**. Your machine builds the app itself, so this can
   take a while.
4. On the **Configuration** tab, enter your OpenRouter API key and save.
5. Start the app and press **Open web UI**. Create your account straight away: the first account
   becomes the owner, and sign-up then closes.

Everything else is optional and starts switched off. The **Documentation** tab explains each part.

## Before you install

- **Anyone with a chat account can control your home.** Unlocking doors and disarming alarms are blocked
  to begin with. Add to **Blocked actions** whatever else should be out of reach, such as `cover.*`.
- **Your words leave your home.** Requests, the memories that go with them and the device states that
  are looked up go to OpenRouter and the model you choose. Do not store passwords in memories.
- **It costs money to run.** Practice stops at a daily budget you set, 1 US dollar to begin with. Chat
  and speech have no such limit here, so set one on your OpenRouter key.
- Do not open ports 3210 and 3211 to the internet.

The app is a hobby project, without any guarantee. The projects it is built from are listed in
[LICENSES.txt](LICENSES.txt).
