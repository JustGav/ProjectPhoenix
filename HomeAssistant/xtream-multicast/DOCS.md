# Xtream Multicast

A helper for the Xtream Tunnel app. Xtream Tunnel keeps to its own private network
so that TV traffic can only leave through the VPN, and multicast cannot reach your
home network from there. This app sits on the home network and passes the finished
stream on.

There is nothing to set here. Start it and leave it running. The address, port and
buffer are on Xtream Tunnel's **Configuration** tab.

It only accepts connections from other Home Assistant apps, and only sends to
multicast addresses.
