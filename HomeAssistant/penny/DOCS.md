# Penny

An assistant you chat with. It remembers facts about your home, controls Home Assistant,
and gets better by practising what you ask it.

| Part | What it does here |
| --- | --- |
| [OpenJarvis](https://github.com/open-jarvis/OpenJarvis) | The assistant: works out the steps, uses the tools, keeps the memories |
| [Harness²](https://github.com/google-research/harness2) | The learning: practises requests and improves the assistant's instructions and skills |
| [Open WebUI](https://github.com/open-webui/open-webui) | The chat page |
| [ha-mcp](https://github.com/homeassistant-ai/ha-mcp) | The MCP connection to Home Assistant |
| [OpenRouter](https://openrouter.ai) | Runs the chat and embedding models |

## Set up

1. On the **Configuration** tab, enter your OpenRouter API key and save.
2. Start the app and press **Open web UI**. Create your account straight away: **the first
   account becomes the owner**, and sign-up then closes.
3. Ask for something, such as "Turn on the kitchen light".

The chat has its own address, port 3210, because Open WebUI cannot run inside a Home
Assistant page. Anyone with a chat account can control your home, within the blocked actions.
You can add people in Open WebUI under **Admin Panel**, **Users**.

## Memories

Tell it something lasting in a chat ("The bedroom fan is plugged in to the desk socket") and it keeps
that for every later chat. Each memory is either shared or belongs to one person:

- **Shared** facts are true for the whole home, and are used for anybody.
- **Personal** facts, such as "My office is the small one" or "I like short answers", are used
  only when that person asks. Nobody else's chat can see or remove them.

The assistant knows people by their chat account, so give each person their own. It decides which kind
a fact is, and you can say so: "Remember this for everyone", or "just for me".

Its page in the Home Assistant sidebar lists every memory, whoever it belongs to. You
can add and remove them there, and change who each one is for. The memories that fit best are found with the embedding model.

Memories are sent to the models you choose on OpenRouter, so do not store passwords or codes.

## Name and personality

The assistant is called **Penny** and jokes like her namesake. Change **Name** and
**Personality** on the Configuration tab. The sidebar keeps the name Penny. The personality
only affects the wording: what the assistant does, and its rules, stay the same.

## Who do we love?

Ask that in a chat and it plays a sound instead of answering. Save the sound as
`who-do-we-love.mp3` in this app's folder, whose name ends in `_openjarvis`, on the
`addon_configs` network share. No sound comes with the app.
Until it is there, the question gets an ordinary answer.

## Voice

Press the speaker under an answer to hear it. To have every answer read aloud, open your own
**Settings** in the chat, then **Audio** under Personal, and turn on **Auto-Playback Response**.
Each person can also set their own voice there.

**Speech model** and **Voice** on the Configuration tab set who speaks. To begin with that is
Jessica from ElevenLabs, a playful young American voice. An owner can also change both in the chat,
under **Settings**, then **Audio** under Capabilities. Save after choosing a model, and the list then
shows that model's voices. The latest change counts, wherever it was made.

| Speech model | Voice | About |
| --- | --- | --- |
| `elevenlabs/eleven-v4-turbo` | `jessica`, `laura` | Lively. About 4 cents per 1000 letters |
| `google/gemini-3.8-flash-tts` | `Aoede`, `Leda` | Follows **Speaking style** |
| `hexgrad/kokoro-82m` | `af_heart`, `af_bella` | Plainer. About 0.1 cents per 1000 letters |

**Hear the voice** on the sidebar page plays a sample. Answers that are read aloud are sent to
the speech model on OpenRouter, and the sidebar page shows what that has cost this month.

## Learning

Every night the app goes over new requests that did something in your home. Harness² tries
each one again, changes the assistant's instructions or writes a skill, and tries that.

- **Practice never touches your home.** It can read states, but every action is pretended.
- A change is kept only if its rehearsal does what you asked and nothing else, and earlier
  requests still come out the same.
- Each kept change is a new version. Press **Use this** on the sidebar page to go back to
  an older one.
- Saying "No, I meant the other TV" helps: practice uses what you said next.

Learning stops when it reaches the **daily learning budget** or the **daily learning
requests**, and goes on with the same request the next time. The budget relies on the cost
that OpenRouter reports with each answer.

### Free models

OpenRouter limits models that end in `:free` to 20 requests a minute, and to 50 a day (1000
once you have bought $10 of credits). A request that needs several steps uses one for each,
and memory searches and chat titles count too. Learning keeps to 12 a minute to leave room for
chat, so practice takes longer. Set **Daily learning requests** to what you can spare.

### What it can't do yet

When you ask for something it has no tool, sensor or device for, it puts that on a to-do list in
Home Assistant, with what is missing. Make a list under **Settings > Devices & services > Local
to-do**, and enter it as **List of things it can't do** on the Configuration tab.

- Every answer that sounds like "I can't" is also checked afterwards, in case it forgot.
- At night it tries what is on the list again, and practises one of them. What works by then is
  ticked off. Things that need a new sensor or a change to this app stay on the list for you.
- You can say "put that on your can't do list" or "what can't you do?".
- Everybody who can open Home Assistant can read the list, so it is told to leave out names and
  anything private.

## What it may not do

**Blocked actions** are checked by the app itself, so neither a chat nor learning can get
round them by asking. Unlocking doors and disarming alarms are blocked to begin with. Add
`cover.*` to protect garage doors. Restarting Home Assistant, backups and app management
are always blocked.

Scripts and automations that it starts can still do whatever you built them to do.

## Films and series

With a **Silo** media library at home, it can look up what you have and open it on a TV with the
Silo app. Set **Silo address** and **Silo API key** on the Configuration tab. In Silo, create the
key in the admin area under Sign-in & Security, API Keys, with only the scope `catalog:read`. That lets it search, and
nothing more. The TV needs the Android TV Remote integration in Home Assistant.

## YouTube on your PC

It can search YouTube, offer five choices, and play the one you pick on your PC. The PC needs
HASS.Agent, connected to Home Assistant through MQTT. Set **Main PC** to its device name there,
and add a command in HASS.Agent:

- Type **LaunchUrl**, entity type **Button**, name `youtube`
- URL `https://www.youtube.com/watch?x=`

That address comes first in everything the command opens, so it can only open YouTube.

## Hibernating your PC

Say "hibernate the PC". It can also put the PC to sleep or lock it, and it checks that the PC really
went off. HASS.Agent on the PC needs commands called `hibernate`, `sleep` and `lock`, shown in Home
Assistant as buttons.

## Carrying on with it on another TV

Say "I want to watch what was on in the living room upstairs", also after turning the TV off. It
looks at what the TV had open in the last 12 hours, asks Silo which title that was and how far it
got, and can open it on the other TV and pause it there. List your TVs under **TVs to carry on
watching on**.

- This works for titles from Silo. For other apps only the app's name is known, and live channels
  cannot be paused.
- You may hear the title for some seconds before it is paused.
- Silo closes a title that stays paused, usually after 15 minutes. Its place is kept.

## Who is at the door

Ask who is at the front door, and it looks through the **Front door cameras** you chose, says what
it sees and shows the pictures. It cannot look through any other camera.

- The pictures go to OpenRouter and your chat model, which has to be one that can see pictures.
  This only happens when someone asks.
- It describes people, and does not try to recognise them.
- A Blink camera is asked for a new picture, which takes up to 20 seconds.
- In the chat page the pictures stay with the chat until you delete it.

**Other outside cameras** adds places such as the driveway in the same way. It says which people,
cars and things it sees there, and never who somebody is.

## The weather, alarms and power

- Set **Weather** to your weather entity, and ask about today, the week or the next hours. "Send me the
  weather every morning at 7:30" starts a chat with it every day.
- "Wake me up at 7 on weekdays" rings your phone on its alarm volume every half minute, for up to ten
  minutes, until you press **Stop** or tell it to stop. This needs the Home Assistant app for Android and
  your phone under **Phones**. Keep your own alarm for a morning that matters: this one needs your
  network, your phone's connection and Home Assistant to be up.
- "How much is the PC using?" reads every plug and meter that measures power.

## Going out

Say "I'm going out". It asks for how long, and says which lights and other things are still on. What
it looks at besides lights is under **Check when leaving**. It turns nothing off before you agree.

With a **Heating mode**, an input_select with the options Home and Away, it chooses Away when
everybody is out for three hours or more, and Home an hour before you are back. Your own automations
decide what each mode does. If somebody's **People** entity has no location, it asks whether they stay.

## Calendar and reminders

Ask what is happening today, or tell it about an appointment or something to be reminded of. It uses
a calendar in Home Assistant, and can add, move and remove entries there.

- Choose the **Shared calendar** and **Shared tasks** on the Configuration tab, and give each person
  a calendar and list of their own. They have to be ones that Home Assistant can write to, such as a
  **Local Calendar** and a **Local To-do** list.
- What you add is private, unless you say that it is shared, or for both of you. It knows you by the
  name of your chat account, and never shows one person's calendar or list to another.
- That goes for this assistant only. Everybody who can sign in to Home Assistant can open every
  calendar and list there.
- Shared events are copied to everybody's own calendar within a minute, marked with "(shared ...)" in
  their notes. Change or remove the shared one, as a changed copy is put back. Of something that
  repeats, the next 30 times are copied.
- If you leave out the time of an appointment, it asks. A reminder with a day but no time lasts all day.
- An entry does not alert anybody by itself. Make an automation in Home Assistant with a
  **Calendar** trigger that sends a notification.
- Removing an entry cannot be undone.

## Music on the speakers

With **Music Assistant**, it can search for music, offer five choices and play the one you pick in
one or more rooms. It waits until the speakers really play before it says so, and tells you which
rooms failed. It asks first before it replaces a TV's sound. List your rooms under
**Music speakers** on the Configuration tab.

It can also look after your playlists: make one, add songs from a search or the one playing now,
take songs out, move them, and rename or delete a playlist. For this it needs a **Music Assistant
access token**, which you make in your own profile there. The token acts as you, for everyone who
uses this assistant.

- New playlists are kept by Music Assistant, so one can mix songs from all your music services.
- Songs can also be added to and taken out of playlists on YouTube Music. Renaming or deleting one
  has to be done there.
- It asks before it deletes a playlist, and first saves a copy in the folder `removed-playlists` of
  this app's configuration folder. Music Assistant can import that file again.

## Talking to it from a PC

The [Hey Penny](https://github.com/JustGav/ProjectPhoenix/tree/main/HomeAssistant/penny-listener)
program for Windows waits for "Hey Penny" and then talks to the assistant on port 3211. It works out
what you say on the PC itself, and only sends the words.

Pair each PC on the app's page in the sidebar, under **Listeners**. It belongs to one person, and
whoever speaks to it is treated as that person. You can remove it there too.

## Talking to it from a phone

The [Penny app for Android](https://github.com/JustGav/ProjectPhoenix/tree/main/HomeAssistant/penny-android)
signs in with your chat account and talks by voice only.

The assistant can also speak first there. When it has something to tell you, the app shows a
notification. Tap it, and it says what it has to say and listens to your reply. Turn on **Let Penny
start conversations** in the app's settings, and press **Try it**. It works wherever the app can reach
your home. When it does not answer within 20 seconds, your phone under **Phones** is told through Home
Assistant instead.

## Good to know

- Set everything on the Configuration tab. Apart from the speech model and voice, changes in
  Open WebUI's own admin settings are lost when the app restarts. Chats and accounts are kept.
- The model list in the chat also shows the model that writes chat titles. Choose the one
  with the assistant's name. The other one cannot see or control your home.
- The answer appears once every step is done, so a request such as turning on a TV can take
  up to a minute.

## Movement, and chats that it starts

- Give each room's **Motion sensors** on the Configuration tab. The assistant follows them, so it knows
  where there is movement and when a room was last in use. It does nothing with that by itself.
- Ask to be told about something: "tell me when somebody is in the garage", "let me know when the
  washing machine is done", "tell me every time the back door opens after 22:00". When it happens, the
  assistant starts a new chat with you. With your phone under **Phones**, it is announced there too.
- You are told once, unless you ask for every time, and at most 10 times an hour.
- "What are you watching for?" lists them, and "stop telling me about the garage" ends one.
- A chat page that is already open shows the new chat after it is loaded again.
