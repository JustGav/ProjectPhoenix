# The Peeps

> **Strong language.** One of the two swears in every line. You can turn that off.

Ask about your home, and two voices answer. The calm one tells you, slowly. The loud one cannot stand how.

> **You:** Hey peeps, what is the temperature?
>
> **Calm:** The air outside is a gentle nine degrees. Inside, the average rests at seventeen and a half. Mmmmm.
>
> **Loud:** Nine degrees? That is goddamn freezing, man! Just give the man the numbers without all that poetic shit!

This is a small app beside [Penny](https://github.com/JustGav/ProjectPhoenix/tree/main/HomeAssistant/penny). It does not need her and changes nothing about her.

## Install

1. In Home Assistant's app store, add this repository: `https://github.com/JustGav/ProjectPhoenix`.
2. Install **The Peeps**.
3. On the **Configuration** tab, enter an [OpenRouter](https://openrouter.ai) API key. Each question costs a little.
4. Start the app and open it. Type a question and press **Ask**.

**Save** puts the argument in the folder `Peeps` of Home Assistant's media, as an MP3 and a text file.

## Good to know

- They read the weather, the thermostats and which lights are on, each time you ask. Add more under **More readings**.
- They are told to say so when they do not know something. They are chat models, so do not rely on them for anything that matters.
- They can only talk. They cannot switch or change anything in your home.
- The names and values of those readings, and your question, go to OpenRouter and the models you choose.
- You can change both characters and voices. The voices are the speech model's own stock voices, not copies of anyone famous. Please do not use this to pass anyone off as saying something they did not.
- You type to them. They do not listen for "Hey peeps".

Built with Python, [aiohttp](https://github.com/aio-libs/aiohttp) (Apache-2.0) and [FFmpeg](https://ffmpeg.org) (GPL, from Alpine Linux).
