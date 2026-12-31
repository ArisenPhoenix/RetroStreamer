# Connection types plan

Status: design agreed 2026-12-31. Phases 1 and 2, Android, are built.
Phase 3, the desktop, is written too, and not yet tried on Windows.

## Goal

Let a player choose how a client reaches the host, for networks where the normal
way does not work well. Some controlled Wi-Fi lets a UDP VPN connect and then drops
a large share of its packets. Controls and audio get through, and video breaks up.

ArchStreamer as it works today stays the default. A client that never opens this
setting sees no difference, and every connection type can be set up by hand without
ArchStreamer's help.

## Connection types

| Type | WireGuard endpoint | Needs `wstunnel` | For |
|---|---|---|---|
| **Direct** (default) | none, or a VPN the user runs | no | home network; today's behaviour |
| **VPN** | server, normal port | no | most networks away from home |
| **VPN (port 443)** | server, UDP 443 | no | Wi-Fi that throttles unknown UDP |
| **VPN over TCP** | `127.0.0.1`, through `wstunnel` | yes | Wi-Fi that drops UDP |

Direct runs none of the new code: no tunnel switching, no `wstunnel`, no change to
Host IP and Alt IP. If anything in the other types fails, choosing Direct and
turning on a tunnel in the WireGuard app must still work.

The type is chosen by hand, and stays as set until someone changes it. Whoever looks
after the devices sets it for the others. The app does not measure, suggest or switch
by itself; see [Later](#later).

## Who does what

- **WireGuard** stays a separate app. It holds the private keys and makes the
  connection. ArchStreamer never reads, stores or sends a private key.
- **ArchStreamer** keeps the chosen type, runs `wstunnel` when the type needs it, and
  asks WireGuard to switch to the matching tunnel.
- **`wg_config.py`** on the WireGuard server stays the only thing that creates keys
  and tunnels. It already writes the extra tunnels as `wg-<profile>.conf`.

The WireGuard server and the ArchStreamer host can be different machines, so the
host does not manage WireGuard.

## Profiles and devices

Each profile owns a table of devices. A username plays in one place at a time, but
its devices still need a key and address each: WireGuard sends traffic for a key to
wherever that key was last seen.

Per device, on the host:

| Field | Example | Notes |
|---|---|---|
| name | `phone` | chosen by the user, unique within the profile |
| VPN allowed | off | an admin turns it on |
| VPN address | `10.x.x.4` | the device's address on the VPN |
| tunnel names | `wg-udp443`, `wg-tcp` | one per type the device has; exactly as WireGuard shows them |

Shared by every device, on the host: the host's own VPN address, and the `wstunnel`
address and secret.

A device picks its row by name. The host treats every device alike and does not
need to know what kind it is.

## First connect

1. The client connects at home with Direct, as today, and signs in.
2. The user picks a device from the profile's table, or adds one.
3. If that device may use the VPN, the host sends the shared settings and its tunnel
   names. The client saves them.
4. The user adds the tunnels to WireGuard from the QR codes or files, as today.

Later connections refresh the saved settings. The per-user controls sync
(`ControlsDbPull` and `ControlsDbResponse`) is the pattern to copy.

ArchStreamer's control connection is not encrypted. The host sends the `wstunnel`
secret only when all of these hold:

- the user signed in, and is not on the default password;
- the device may use the VPN;
- the client is on the home network or already on the VPN.

The secret stays out of logs, log bundles and pairing codes. Everyone allowed to use
the VPN shares it, so removing someone means replacing it. It only lets a client
reach WireGuard, which still checks its own keys.

## Android

- Bundle the `wstunnel` binary with the app and run it from the app's foreground
  service. This replaces Termux.
- WireGuard accepts `SET_TUNNEL_UP` and `SET_TUNNEL_DOWN` from other apps. The user
  has to turn on **Allow remote control apps** in WireGuard, which it advises
  against, and approve ArchStreamer once.
- Without that, ArchStreamer names the tunnel to turn on and waits for the host to
  answer. This path must work by itself.

## Windows

- Bundle `wstunnel.exe`. It needs no admin rights.
- Run it with a 10 second limit on one try to connect, and a ping every 5 seconds. Its
  defaults are 5 minutes and 30 seconds, so after a change of Wi-Fi it stayed stuck.
- Start a tunnel with `wireguard /installtunnelservice <file>`, and stop it with
  `/uninstalltunnelservice <name>`. Both need admin rights, and asking each time is fine.
  The file is the encrypted copy that WireGuard keeps of an imported tunnel
  (`Data\Configurations\<name>.conf.dpapi`), so ArchStreamer never sees a key.
- Starting one this way does not stop another, so the old one is stopped in the same step.
  That includes one the user started in WireGuard: tunnels to one server share an address,
  and Windows gives it to one adapter only. If the new one does not come on, theirs is
  started again.
- A tunnel is on when the service `WireGuardTunnel$<name>` runs. Anyone may ask that.
- **Mobile hotspot:** with a commercial VPN on, Windows did not see an internet
  connection to share. These tunnels only carry the home networks (`AllowedIPs`), so
  the Wi-Fi stays the internet connection and should stay shareable. Test this before
  building anything for it; a virtual adapter may turn out not to be needed.
- Devices on that hotspot do not get the laptop's tunnel. Each uses its own.

## Linux

Same split. A NetworkManager connection with the tunnel's name is used if there is one.
Otherwise `wg-quick` runs `/etc/wireguard/<name>.conf` and asks for a password. The
Flatpak cannot start a tunnel, so there it only names the one to turn on, and it has no
bundled `wstunnel`.

On a computer with several accounts, an admin can fill in the details once:
`/etc/xdg/ArchStreamer/ArchStreamer.conf` holds the same `[connection]` keys as a user's own
settings, and `wstunnel.secret` next to it the secret. NetworkManager lets whoever is logged
in at the computer switch its tunnels without a password.

## Changing type during a game

The session carries on over the new connection:

1. The client closes its connection without leaving the session, so the host keeps the
   seat. The host does not pause the game.
2. It switches the tunnel, and starts or stops `wstunnel`.
3. It makes sure the new tunnel is really on, waits for the host to answer, and rejoins.
4. If that does not work, it goes back to the old type and says why.

What exists: the host holds a player's seat for `--player-reconnect-timeout` (60
seconds by default) and gives it back to the same username, game and mode. Rejoining
sends new media endpoints to the address the client now has.

The Android client rejoins by itself. The old tunnel can still answer after WireGuard
ignored a request, for example for a name it does not have. So the host answering does not
prove a switch; the client also checks that a new VPN connection came up.

- **Between VPN types** the device keeps its VPN address and only WireGuard's endpoint
  changes, so the host sees the same client.
- **Between Direct and a VPN type** the address changes. If the old connection did not
  close cleanly, the host gives the seat to a new address only after 5 seconds without
  a heartbeat (`kLiveSeatQuietFor`), so the client has to retry.

## Phases

1. Android: the setting, the bundled `wstunnel`, and tunnel switching (built). The
   connection details come from a QR code or are typed once per device, so the host does
   not change yet.
2. Android: rejoining by itself after a switch (built).
3. Windows and Linux, with the same pieces, including the switch during a game
   (written; Windows is untested).
4. Host: the device table, the shared settings, and the sync, replacing the details
   entered by hand.

Trying the types by hand, on the Wi-Fi that causes the trouble and with the Windows
hotspot, can happen at any point.

## Which host address is used

Decided 2026-12-31: while a VPN type is chosen, the client uses the host's VPN address
from the synced settings. Host IP and Alt IP are left as they are, for Direct.

Trying Host IP first would be a trap. The home address can answer over the VPN, but
the VPN server may rewrite the client's address on the way to the home network. The
host sends video to the address it sees, so the client would connect and get no
picture.

## Later

Not part of this plan. Notes for if choosing by hand becomes a nuisance:

- During a game the client can judge the stream it already receives, with no new
  protocol. Go by frames that arrive complete and on time: TCP turns loss into delay,
  so by loss alone it would always look perfect.
- Only one tunnel can be on at a time, so types cannot be compared side by side.
- The desktop client only reports loss once its receiver has died, so it would need a
  real measurement first.
- A test before a game would need the host to send video-sized traffic on request. A
  few small packets get through even on Wi-Fi that ruins the video.
