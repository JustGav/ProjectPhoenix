# Xtream Tunnel

Your TV player connects to this app instead of to your provider. The app fetches
everything through a Private Internet Access WireGuard tunnel, and only passes
on the channels you have switched on.

## Set up

1. On the **Configuration** tab, enter your PIA login and your provider's
   details. You can paste a whole `get.php?username=...` link as the provider
   address and leave the provider username and password empty.
2. Start the app and press **Open web UI** on its **Info** tab to open the TV
   Channels page. Wait for "VPN connected".
3. Press **Player details**. In your TV player, add an **Xtream Codes** playlist with
   that server and your usual provider username and password. For the server, use
   Home Assistant's local IP address.
4. Remove the old playlist from the player. It still connects directly.

Turn off any VPN on the TV box itself, or it may not reach Home Assistant.

## Choosing channels

- A group's switch sets every channel in it, and channels added to it later.
- A channel's own switch overrides its group. Using the group switch again
  clears those individual choices.
- **Always hide** keeps matching names off, for example `PPV`, whatever their group.
- Choices survive playlist updates, including when the provider gives a channel
  a new number but keeps its name and group.

Your player shows changes after its next playlist update. To see them at once,
update the playlist in the player.

## Favourites

Press the star beside a channel in the TV guide to make it a favourite, and tick
**My favourites** to see only those. Everyone who signs in to Home Assistant has their
own, on every device they use. People who share a sign-in share favourites.

## Players

The cards at the top of the TV guide show every player and what it is playing. Press one
to choose it. Channels you pick in the guide then play there. The players are:

- **This browser**: the page you are looking at.
- **Your TVs**: every TV that Home Assistant can cast to (the Google Cast integration).
  Choose which ones appear with **TV players** on the channel page. Receivers added
  later stay off once you have changed a choice there.
  Casting works over Wi-Fi, and needs no app on the TV. A VPN on the TV must allow local
  network traffic.
- **IP Source 1**, **2** and so on: multicast, which any player on your network can join. There is one
  stream for each of your **Simultaneous connections**, up to 8, so different channels
  can go out at once. The first uses the address and port on the Configuration tab
  (`udp://@239.255.80.1:5004`), the second the next address and a port 2 higher
  (`udp://@239.255.80.2:5006`), and so on. Each card shows its own. It needs the **Xtream Multicast** app, installed and
  running, and works best over network cables. **Open in VLC** downloads a
  small file that opens it in VLC.

Each player has its own channel, volume and controls. The arrows change to the next or
previous channel in the same group.

- **Move here** carries on with a channel on another player. **Play here too** plays it
  on both.
- The **IP Source** cards show what is coming in on each of your connections, and who is
  connected to it, including apps on other devices that use the app's Xtream server. A
  player's card says which source it is on. Stop on a source disconnects everyone. An
  Xtream app that is stopped cannot reopen that channel for a minute. **Send as
  multicast** puts what is on a source on your network as well.
- Each different channel uses one connection to your provider. Players on the same
  channel share one. When all connections are in use, the app asks which channel to
  stop, and nothing changes until you choose.
- If you open something else on a TV, the app leaves it alone and frees the connection.
- TVs and multicast carry on when you close the page. A browser stops.
- If a channel drops, the app reconnects, up to the number of **Retries**. Then it shows
  an Unavailable picture until you press **Try again** or choose another channel.
- **Buffer size** is how many seconds of multicast are held to cover gaps from the provider.
- Browsers and TVs cannot play every video format. Other players usually can.

## Assistant

The **Penny** app, from the same repository, can find channels, read the TV guide, see what is playing, and play and stop channels on
your TVs. It cannot change your channel list, recordings or settings. The app checks with
Home Assistant that a request really comes from it. To allow it, set **Assistant app** on the
Configuration tab to Penny's slug, and **TV app** in Penny's settings to this app's slug. An
app's slug is in the address of its page in Home Assistant.

## Recordings

**To record what is on now**, press the round button on its **IP Source** card. **To record
something later**, press the programme in the TV guide, then **Record**. A red dot marks what is
on the list. Either way the app asks whether to record just that one, or every time it
is on.

**Every time it is on** makes a season pass. Whenever the guide updates, new showings on
that channel are added to the to do list. A pass can be limited to about the same time of
day, or to showings the guide marks as New, and can keep only the latest few. In that case
it deletes its oldest recording when a new one finishes.

**Recordings**, at the top of the guide, opens a page with everything: **My shows**,
the **To do list** and **Season passes**. It works with a mouse, by touch, or with the
arrow keys and Enter. You can watch a programme from the start while it is still
recording, here or on a TV.

- Recordings end when the guide says, plus a margin: 1 minute early and 2 minutes late,
  unless you change it on the Configuration tab. The margin gives way when another
  recording needs the connection.
- A season pass records each episode once. It leaves out repeats of what is recorded, on
  the list, turned down, or deleted in the last 90 days. An episode that was cut short or
  missed is recorded again at its next repeat. Guides have no episode numbers, so
  episodes are told apart by their descriptions. When a guide uses one description for
  every episode, all of them are recorded, which can include repeats.
- If a programme moves in the guide, its recording moves too.
- A recording shares the connection of anyone watching that channel. Otherwise it uses
  one of your **Simultaneous connections**.
- A source that is recording is locked to its channel. Others can join and leave, but
  nobody can change or stop it, or take its connection. When every source is recording,
  only those channels can be played. To free one early, stop its recording.
- A recording never stops what someone is watching. If
  every connection is in use, Home Assistant shows a notification, and the recording
  starts as soon as one is free.
- If the channel drops or the app restarts, the recording carries on, with a gap.
- Finished recordings are MP4 files in Home Assistant's media folder, under
  **TV recordings**. Recording stops when less than 5 GB of space is left.

## Simultaneous connections

**Simultaneous connections** on the Configuration tab sets how many streams can play
at once, across all your devices. At 0 the app uses your provider's own limit. When
all are in use, another stream is refused, and the ones playing carry on. Setting it
above your provider's limit does not raise that limit.

A device playing HLS counts as one connection, until about 20 seconds after it stops.

## TV guide dashboard

The app makes a guide page for the channels you have switched on. To show it on a
dashboard, copy `dashboard/xtream-guide-card.js` to Home Assistant's `www` folder,
add `/local/xtream-guide-card.js` as a dashboard resource (JavaScript module), and
add this card to a panel view:

```yaml
type: custom:xtream-guide-card
app: 0123abcd_xtream_tunnel
```

For `app`, use this app's own slug. It is in the address of the app's page in Home
Assistant, and ends in `_xtream_tunnel`. The card file is in the app's folder on GitHub.

The guide is split by channel group, and shows one copy of each channel: the
version of BBC One and ITV1 for **Your BBC region** and **Your ITV region** on the
Configuration tab, and otherwise the best quality. Hover over
a channel to see what was left out, or untick **Hide duplicates**.

Your player gets the same shorter list. To send it every copy, turn off **Hide duplicate
channels** on the Configuration tab. To use a different copy of one
channel, switch off the copy you don't want on the TV Channels page.

## Extra guide

If your provider has no listings for some channels, set an **Extra guide address** on
the Configuration tab. For Polish channels, use `https://epg.ovh/pl.gz`, and set
**Groups that use the extra guide** to `Polish`. The app matches channels by name,
fetches the guide through the VPN with every refresh, and sends its listings to your
player too. Channels that already have listings keep their own.

## Privacy

- If the tunnel drops, TV stops. The app has no other route to the provider.
- Provider name lookups use PIA's DNS, inside the tunnel.
- Logos and film artwork also come through the tunnel, unless you turn off
  **Fetch logos through the VPN**.
- Only the app's calls to PIA (sign-in and server list) are made directly.
- The rest of Home Assistant and your network are not affected.
- Port 8780 is plain HTTP for your home network. Do not forward it on your router.

## If something is wrong

The top of the TV Channels page says what failed. Two common cases:

- **The provider does not answer PIA.** Some providers block some VPN addresses.
  The app tries several servers in your region by itself and remembers one that
  works. If none do, set another **PIA region**.
- **The provider rejects the certificate.** Turn off **Check the provider's certificate**.
