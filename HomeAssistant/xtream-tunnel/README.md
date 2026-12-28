# Xtream Tunnel

A Home Assistant app that puts your Xtream TV service on every screen in the house, through a
Private Internet Access (PIA) VPN tunnel of its own.

- **Through the VPN only.** TV traffic has no other way out. If the tunnel drops, TV stops. The rest
  of your network is not affected.
- **Your channel list.** Switch groups and channels on or off, and hide duplicates. Your choices
  survive the provider's updates. Your TV player connects to the app and gets the shorter list.
- **A TV guide** to put on a dashboard, with favourites for each person.
- **Play anywhere.** Watch in the browser, cast to a TV, or send a channel out as multicast. Each
  screen has its own channel, and screens on the same channel share one connection.
- **Recordings.** Record what is on now, pick something from the guide, or make a season pass.
  Recordings are MP4 files in Home Assistant's media folder.

## What you need

- Home Assistant OS, or another installation with apps (add-ons), on a 64-bit PC or ARM board.
- A PIA subscription.
- Your own subscription to a TV service with an Xtream login that you are entitled to use. **The app
  comes with no channels, logins or playlists.**

## Install

1. In Home Assistant, open **Settings > Apps > App store**, choose **Repositories** in the menu, and
   add `https://github.com/JustGav/ProjectPhoenix`.
2. Install **Xtream Tunnel**. Home Assistant builds it on your machine, which takes some minutes.
3. Enter your logins on its **Configuration** tab, start it, and open its web UI.
4. For multicast, also install and start **Xtream Multicast**. Nothing needs setting there.

[The guide](DOCS.md) covers the rest, including the guide on a dashboard. What is new is in
[CHANGELOG.md](CHANGELOG.md).

Not connected with or endorsed by Private Internet Access or any TV provider.
