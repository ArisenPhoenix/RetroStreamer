# ArchStreamer Architecture

ArchStreamer is organized around a small set of runtime flows:

1. A host process owns games, users, save data, emulator launch, virtual devices,
   media capture, and active session state.
2. Desktop and Android clients connect through the shared protocol, choose games,
   send controls, and receive media.
3. Shared common code defines the packet formats, normalized input vocabulary,
   catalog identity, pairing data, and portable utilities used by every target.
4. Tools and deployment scripts wrap the same host/client libraries for CLI,
   GUI, diagnostics, packaging, and remote startup.

The source tree is split by responsibility rather than by executable. Headers in
`include/` describe the boundaries; implementation in `src/` mirrors those
boundaries where practical.

## Directory Architecture

- [include](include/ARCHITECTURE.md): public C++ API surface.
- [include/client](include/client/ARCHITECTURE.md): desktop client interfaces.
- [include/common](include/common/ARCHITECTURE.md): protocol and shared data model.
- [include/common/platform](include/common/platform/ARCHITECTURE.md): shared platform contracts.
- [include/host](include/host/ARCHITECTURE.md): host subsystem boundaries.
- [include/tools](include/tools/ARCHITECTURE.md): reusable CLI/tool interfaces.
- [src](src/ARCHITECTURE.md): implementation layout.
- [src/client](src/client/ARCHITECTURE.md): desktop client runtime.
- [src/common](src/common/ARCHITECTURE.md): shared implementation.
- [src/common/platform](src/common/platform/ARCHITECTURE.md): POSIX/Windows common adapters.
- [src/gui](src/gui/ARCHITECTURE.md): Qt GUI composition.
- [src/host](src/host/ARCHITECTURE.md): host runtime implementation.
- [src/tools](src/tools/ARCHITECTURE.md): executable entry points and probes.
- [branding](branding/ARCHITECTURE.md): packaged visual/application identity assets.
- [docs](docs/ARCHITECTURE.md): durable design and behavior notes.
  The [host library split plan](docs/library-split-plan.md) sets library boundaries and order.
- [mobile](mobile/ARCHITECTURE.md): Android client architecture.
- [mobile/android](mobile/android/ARCHITECTURE.md): Android app module and package layout.
- [runtime_cadence](runtime_cadence/ARCHITECTURE.md): sidecar state service.
- [deploy](deploy/ARCHITECTURE.md): installation and packaging flow.
- [scripts](scripts/ARCHITECTURE.md): developer and environment automation.
- [shared](shared/ARCHITECTURE.md): checked-in runtime data shared across targets.
- [third_party](third_party/ARCHITECTURE.md): vendored external code boundaries.

Host subdirectories have their own architecture notes for the current cleanup
boundaries:

- [host/contracts](include/host/contracts/ARCHITECTURE.md): shared present/audio/seat/launch language.
- [host/emulator_ipc](include/host/emulator_ipc/ARCHITECTURE.md): commands to a running emulator.
- [host/gpu](include/host/gpu/ARCHITECTURE.md): GPU enumeration and the session GPU choice.
- [host/client](include/host/client/ARCHITECTURE.md): host-side stream policy.
- [host/emulators](include/host/emulators/ARCHITECTURE.md): emulator backends, config, processes, and save profiles.
- [host/catalog](include/host/catalog/ARCHITECTURE.md): game catalog, metadata, saves, and user credentials.
- [host/console](include/host/console/ARCHITECTURE.md): launch content resolution.
- [host/admin](include/host/admin/ARCHITECTURE.md): what the GUI uses to configure and watch a host.
- [host/db](include/host/db/ARCHITECTURE.md): persistence APIs.
- [host/video](include/host/video/ARCHITECTURE.md): present surfaces and outbound video.
- [host/audio](include/host/audio/ARCHITECTURE.md): streaming audio taps.
- [host/hardware](include/host/hardware/ARCHITECTURE.md): leftover physical adapters (launch-env, local pads).
- [host/lobby](include/host/lobby/ARCHITECTURE.md): pre-session lobby and join admission.
- [host/session](include/host/session/ARCHITECTURE.md): active session lifecycle.
- [host/user](include/host/user/ARCHITECTURE.md): user-facing sync.
- [host/input](include/host/input/ARCHITECTURE.md): emulator-visible peripherals.

## Channel Model

This project has three separate channels:

1. Session/control channel: reliable messages for hello, role changes, and seat assignment.
2. Input channel: low-latency controller packets from player clients to the host.
3. Media channel: GStreamer video/audio from the host to every client that requested media.

The current control prototype uses TCP-framed protocol packets. Controller input remains UDP because late input is worse than dropped input for gameplay.

Integrated control-channel smoke test:

```text
./build/host_runner --dry-run --control-port 45555 --clients 1
./build/session_client --host 127.0.0.1 --port 45555 --username test_user --mode singleplayer --players 1 --controller 0 --game 0
```

Integrated host-runner session smoke test:

```text
./build/host_runner --control-port 45555 --input-port 45454 --clients 1
./build/session_client --host 127.0.0.1 --port 45555 --input-port 45454 --username test_user --mode singleplayer --players 1 --controller 0 --game 0
```

In session mode, `host_runner` receives the selected game, requested session mode, and controller metadata from clients before launching RetroArch. Save-profile username prefers the host player when Host is Player (`host_hello` username); otherwise the first remote client with `requested_players > 0`; otherwise the first connected client. If client controller VID/PID metadata is available, `host_runner` hides those physical devices from RetroArch's SDL2 controller discovery and exposes only the ArchStreamer virtual pads.

The client declares whether it wants a `singleplayer` or `multiplayer` session. A singleplayer session can start as soon as one player is available. A multiplayer session waits until the selected game's minimum player count is available; until external metadata exists, scanned games default to `min_players=1` and `max_players=2`, and multiplayer mode requires at least two players. Direct `host_runner` launches use the same metadata checks through `--mode singleplayer|multiplayer`. If the session timeout elapses before enough players arrive, the host sends an `ErrorPacket` to connected clients and does not launch RetroArch.

A multiplayer game launches with a virtual pad on every port the game takes (`player_capacity`: its `max_players`, capped at `MaxRetroArchPorts`), so it can start at the minimum and fill up later. A Multiplayer hello for a running Multiplayer game of the same title takes the lowest free port (one never seated, or one whose player left for good) through the session's join queue, which sends the same Welcome → Seats → Ready → MediaEndpoint → SessionStarting a reconnect gets. When every port is taken the host answers "this Multiplayer game is full". A player whose port was given away comes back as a new player, not a reconnect.

A still-connected seat is handed to a new connection under the same username only when that connection comes from the seat's own address, or the seat has sent no heartbeat for 5 s; anyone else gets "<name> is already playing on another device".

The control channel now has explicit lifecycle packets:

- `SessionReady`: seats are assigned and the session has enough players.
- `SessionStarting`: host-side input routing is ready and RetroArch launch is beginning.
- `SessionEnded`: the game session ended or the host stopped it.

The CLI tools use `HostApp` / the concurrent lobby (`ActiveSessionSlot`) and `ClientApp` as the current reusable session layer. `ClientApp` wraps catalog sync, game filtering, controller metadata, media startup, heartbeat, and input streaming behind callbacks so a GUI can bind those events to state instead of duplicating the CLI flow.

Clients send `ViewerHeartbeat` on the TCP control channel once per second after `SessionStarting`. This applies to player clients and viewer-only clients. The host monitors those heartbeats during gameplay and stops the session if a client disconnects or exceeds `--client-timeout` seconds without a heartbeat.

`ViewerHeartbeat` also carries the client's wanted stream **quality** (`MediaQualityTier`: bitrate/FPS) and stream **size** (`MediaStreamSize`: 540p–1440p or Auto). Those are separate so a tall ultrawide client can request 1440p height without forcing “very high” bitrate, and vice versa. The host merges them into `VideoEncodeSettings` using the session capture resolution as the aspect-ratio source.

## Code organization

Shared helpers and session/protocol code own **what** happens and **when**. Platform translation units own **how** that step is done on this OS.

Concrete shape:

- Public headers declare a small portable API (`ChildProcess`, path helpers, discovery sockets, `raise_video_window`, session slot lease, launch environment).
- CMake selects `posix_*.cpp` or `windows_*.cpp` implementations. Downstream code includes the public header, not the platform source.
- Product/process logic stays **outside** the platform files: soft-keyboard policy, session encode ceiling, seat reconnect, Ryujinx profile naming, and similar belong in shared host/client modules. Platform code should still make sense if the product were renamed (`raise_window(pid)`, `kill_process_tree(pid)`, open a discovery socket).

That keeps dual-OS bugs localized (Windows Job Objects vs `PR_SET_PDEATHSIG`, X11 restack vs `SetForegroundWindow`) without forking session behavior per platform.

## Game Metadata

`games.sqlite` (`game_meta`) owns catalog identity. Directory scan discovers ROMs and
new titles, then binds known files by path / id / stem and only refreshes
`content_path` (and launch metadata). Catalog edits update the DB and rewrite
`ROMS/Meta/*.json` so rescans cannot resurrect path-derived duplicate ids.

The scanner looks for metadata in a parallel tree next to the ROM tree. With ROM root
`<Gaming>/ROMS/Games` (set in Settings / `--rom-root`; no built-in machine path),
metadata defaults to `<Gaming>/ROMS/Meta`. Updates/DLC packs (and unpacked Switch
NCAs) live under the sibling `<Gaming>/ROMS/DLC/<System>/<game_id>/`, keyed to
`game_meta.game_id` (filesystem-safe leaf; `:` → `_`). Catalog renames of
`game_id` rename that directory. `content_stem` still keys per-user Switch saves
and is used only to match/migrate legacy stem-named DLC folders and NSP names.

Metadata mirrors the ROM's relative path and replaces the ROM extension with `.json`:

```text
Games/SNES/Super Bomberman.sfc
Meta/SNES/Super Bomberman.json
DLC/Switch/sha256_ab12…/   # UPD/DLC NSPs + registered/ NCAs (global, game_id leaf)
```

Metadata can override provisional scan fields for *new* titles and declares the modes
and local player counts supported by one emulated game instance. Those mode fields are
also persisted in `games.sqlite` as `game_play_modes` (Catalog tab → play_modes):

```json
{
  "name": "Super Bomberman",
  "system_name": "Super Nintendo Entertainment System",
  "modes": {
    "single": true,
    "multi": true
  },
  "min_players": 1,
  "max_players": 4
}
```

If metadata is missing, the scanner uses `single=true`, `multi=true`, `min_players=1`, and `max_players=2`.
Catalog sync writes the same defaults into `game_play_modes`.

## Game Selection

The host owns the available game catalog. Clients request `GameList`, render it in the GUI, then send the chosen `game_id` in `ClientHello` or `ClientConfig`.

This keeps clients from inventing paths or core settings. `game_id` is a stable host-defined identity hash, while the host keeps the local launch path privately in `HostedGame.content_path`.

Game identity is derived from canonical fields:

```text
system_key
canonical_name
version
language
region
```

The readable `identity_key` is:

```text
system=<system_key>
name=<canonical_name>
version=<version>
language=<language>
region=<region>
```

`game_id` is `sha256:<hex>` of that identity key. `language` defaults to `en`; `version` and `region` default to `unknown`. Metadata can override `system_key`, `canonical_name`, `version`, `language`, and `region`. This keeps ids stable across ROM path changes, while still allowing the client to inspect/filter the readable identity fields.

Catalog sync uses two independent revisions:
- `catalog_offerings` → `GameListRequest.client_catalog_revision` (shared catalog)
- `user_game_blocks` (per username) → `LobbyPresence` / `ClientHello`
  `client_blocks_revision` + `CatalogUserBlocks` (full or unchanged)

Matching revision → empty unchanged reply; mismatch → full payload. Clients cache
each side separately so only the changed half is resent.

The CLI client stores this at `$XDG_CACHE_HOME/archstreamer/catalog.json`, or
`~/.cache/archstreamer/catalog.json` when `XDG_CACHE_HOME` is not set (Windows:
`%LOCALAPPDATA%\archstreamer\catalog.json`).

## Game Assets

The **host** art root is authoritative. With ROM root `<Gaming>/ROMS/Games` (Settings /
`--rom-root`; no built-in absolute Gaming path), art defaults to the sibling
`<Gaming>/ROMS/Art` when `--art-root` / Settings art root is empty. Absolute catalog
defaults are empty until the user configures them.

The art tree is based on `asset_key`, not ROM path. `asset_key` is:

```text
<system_key>/<canonical_name>/<language>/<region>/<version>
```

Images live in a directory per game under `Art/`:

```text
Art/snes/super-bomberman/en/unknown/unknown/grid.png
Art/snes/super-bomberman/en/unknown/unknown/hero.png
Art/snes/super-bomberman/en/unknown/unknown/logo.png
Art/snes/super-bomberman/en/unknown/unknown/icon.png
Art/snes/super-bomberman/en/unknown/unknown/boxart.png
Art/snes/super-bomberman/en/unknown/unknown/screenshot.png
```

Until a game has art on the host, the GUI uses `Art/default/default_image.png` as a
placeholder. After `GameList`, clients request missing roles over the control channel
(`ArtAssetRequest` / `ArtAssetResponse`) and cache bytes under
`$XDG_CACHE_HOME/archstreamer/hosts/<host-id>/Art` (Windows:
`%LOCALAPPDATA%\archstreamer\hosts\<host-id>\Art`). Clients do **not** need a shared
Gaming art tree; Steam ROM Manager / `sync_srm_art_into_catalog` populate the **host**
art root.

The host asset provider also accepts common aliases such as `portrait`, `capsule`,
`wide`, `background`, `cover`, and `screen`.

`asset_probe <content-root> [metadata-root] [assets-root] [--create-dirs]` lists the
expected asset directories and can create the empty directory tree.

Multiple clients can select the same `game_id` before RetroArch is launched. `session_lobby` tracks connected clients in `SessionPlan` and validates that late joins match the active game and session mode.

Client-side catalog filtering is presentation-only. The host still validates the selected game, mode, and player counts authoritatively. The current client filter modes are:

- `any`: show the full catalog after optional system filtering. If no explicit session mode is selected, send `singleplayer`.
- `single`: show games with `single=true` and send `singleplayer` by default.
- `multi`: show games with `multi=true` and enough `max_players` for the requesting client, and send `multiplayer` by default.

System filtering matches the display system name and common acronyms such as `SNES`.

## Roles

Each client supplies a stable `username` in `ClientHello`. This is the host-side identity for per-user save data, save states, and future preferences. Usernames are intentionally restricted to letters, numbers, underscores, and hyphens so they can safely become part of a save directory name.

`display_name` is separate and should be treated as presentation text for the GUI. It can change without moving saves.

A client that selects zero controllers is a viewer. It can still receive video/audio, but it does not get RetroArch ports and should not send controller input.

A client that selects one or two controllers is a player client. Local player index `0` and `1` are mapped by the host to RetroArch ports. The client GUI should show this mapping after each `SeatAssignment`.

The CLI exposes this as `--role player|viewer`. Viewer role forces `requested_players=0`, skips controller capture, keeps the TCP heartbeat alive, and is intended to receive only media once the GStreamer path exists.

The host can also reserve one local player slot. When enabled, remote player assignment starts after the host port.

In session mode, a host local controller is represented as client id `0`. `host_runner --bridge-controller <index> --control-port <port> <game>` makes the host player one and routes the selected SDL2 controller through the same `InputRouter` and `SeatAssignment` path used by remote clients. For multiplayer, the host counts as one player toward the selected game's minimum player requirement. For singleplayer, the host alone can satisfy the session and launch without waiting for a remote client.

The host CLI exposes this as `--host-role player|viewer` (default `viewer`). Host viewer mode does not create a local input seat. Host player mode requires `--bridge-controller` and reserves RetroArch port 0. **Host Player** runs RetroArch on the real display with video streaming off (use Host Viewer to stream to clients on this PC or the LAN). Host Viewer enables the virtual capture display and RTP fanout when `--video` / `--audio` are on.

Video/audio streaming defaults **on** (`--video` / `--audio`; disable with `--no-video` / `--no-audio`). When video is enabled, RetroArch runs on the virtual capture display. Client `wants_video` / `wants_audio` decide which remotes get RTP fanout. The host always reserves loopback destinations at the base `--video-port` / `--audio-port` so the GUI can toggle **Watch stream locally** mid-session without changing seats (host cannot become a player mid-session).

When audio streaming is enabled without an explicit `--audio-source`, a dedicated host (Viewer) creates a Pulse/PipeWire null sink so speakers stay quiet unless **Watch stream locally** plays the RTP feed. Single-session uses `archstreamer`; concurrent session slots use `archstreamer-0`, `archstreamer-1`, … so each client hears only that slot. **Host Player** keeps the real display and default sink so singleplayer local play works; video streaming is disabled in that mode (use Host Viewer to stream to clients on this PC or the LAN).

Same-machine client+host: run Host as **Viewer** with streaming on, then on the Client tab use **This PC** (`127.0.0.1`) or LAN discovery (announcements also target loopback).

After a session starts, the host reopens the TCP control port for active-session joins. Late clients must select the same game and session mode as the active session. New late viewers can join with `requested_players=0`. Player clients cannot claim new seats after launch because RetroArch port assignment is fixed, but disconnected players can reconnect to their existing reserved seats.

Viewer disconnects do not stop the game session.

Player clients use a reserved-seat reconnect path. If a player control connection closes or misses heartbeats, the host marks that participant `Disconnected`, neutralizes that client's assigned virtual pads, and keeps the RetroArch seats reserved for `--player-reconnect-timeout` seconds. A reconnecting client with the same username, same game, same session mode, and same requested player count receives the original `client_id` and current seat assignment, so input resumes into the same RetroArch ports.

If the reconnect timeout expires, the host stops the session for now. This establishes the state model needed for future replacement-player handling, where the host or GUI can intentionally hand the reserved seats to a different user.

Media sender processes are owned per connected client id. Viewer disconnects stop only that viewer's audio/video senders. Player disconnects stop that player's media senders while preserving the input seats, and reconnecting players get fresh per-client media endpoints when they reclaim the same client id.

Clients can query active session state with `ActiveSessionInfoRequest`. The host returns the current game, mode, assigned player count, connected/disconnected player counts, viewer count, and media availability. Before a session starts, the same request returns `active=false`.

## Windows Direction

Windows is a first-class target for both **client** and **host**. The Windows client is shipped and in daily use; the Windows host path exists behind `-DARCHSTREAMER_BUILD_HOST=ON`.

### Shared platform layer

Platform-specific APIs stay behind compile-time platform objects. Downstream code includes the normal public headers and uses `ChildProcess`, `TcpStream`, `TcpListener`, and `UdpSocket`. `common/platform/default_platform.hpp` selects the concrete implementation once. On non-Windows that maps to the Posix types; on Windows it maps to Winsock2/`CreateProcess` implementations in `windows_socket` / `windows_process`. Portable cache/home/username helpers live in `common/platform/paths.hpp`, with `posix_paths.cpp` / `windows_paths.cpp` selected by CMake. Discovery sockets, process utilities, audio device enumeration, launch environment, video-window geometry, and session slot leases follow the same `posix_*` / `windows_*` split.

Controller capture follows the same rule. Downstream code includes `client/controller_backend.hpp` and uses `ControllerBackend`. CMake selects the implementation with `ARCHSTREAMER_CONTROLLER_BACKEND`; the current supported value is `sdl2`, which aliases `ControllerBackend` to `Sdl2ControllerBackend`. On Windows, ship/copy `SDL2.dll` with the binary.

Also shared across client and host on Windows:

- CMake `WIN32` source selection and dependency discovery (vcpkg / `find_package`, not Linux-only pkg-config)
- App data paths under `%LOCALAPPDATA%` (cache, art, saves) instead of XDG/`HOME` layouts
- LAN discovery via `GetAdaptersAddresses` (`windows_discovery_net.cpp`)
- GStreamer installed and on `PATH` (`gst-launch-1.0` today; in-process pipelines later)
- Child processes assigned to a Job Object with `KILL_ON_JOB_CLOSE` so orphaned `gst-launch` receivers die with the GUI

### Windows client

Client responsibilities: TCP/UDP session protocol, SDL2 controller capture, catalog/art cache, GStreamer media receive (`d3d11h264dec` / `d3d11videosink` preferred), pad on-screen keyboard, and remoted keyboard via Win32.

Client-specific notes:

- Video sinks: `d3d11videosink` with `qos=false` / `max-lateness=-1` so late-but-valid frames are not dropped under Wi‑Fi jitter
- Audio via WASAPI (`wasapi2sink` / `autoaudiosink`) when GStreamer plugins are present
- Optional Qt GUI without the Linux host stack (`ARCHSTREAMER_BUILD_HOST=OFF`)
- Windows Firewall notes for inbound RTP media ports (same class of issue as Linux)

### Windows host

Host interfaces already exist (`VirtualGamepadBus`, `RetroArchProcess`, `MediaServer` via `default_host_platform.hpp`). Linux fills them with uinput, gamescope/Xvfb/VirtualGL capture, and Pulse/PipeWire. Windows implementations:

- **Virtual pads:** ViGEmBus (`ViGEmGamepadBus`, loads `ViGEmClient.dll` at runtime)
- **Display capture:** GStreamer `d3d11screencapturesrc` (desktop) instead of gamescope PipeWire / Xvfb + `ximagesrc`
- **Audio loopback:** GStreamer `wasapisrc loopback=true` instead of Pulse/PipeWire monitors
- **Switch:** managed Yuzu/Ryujinx under `%LOCALAPPDATA%\archstreamer\`

Enable with `-DARCHSTREAMER_BUILD_HOST=ON` / `.\build_windows.ps1 -BuildHost`. Deps: `deploy/windows/install-deps.ps1`.

### Flatpak host

Flatpak GUI Host tab launches a **native** `host_runner` via `flatpak-spawn --host` (Settings → Native host_runner / `ARCHSTREAMER_HOST_RUNNER`). Gamescope/uinput/Yuzu stay on the host OS — not inside the KDE sandbox.

### Remaining follow-ups

- Windows video sink is still a separate top-level window (xid embed is Linux-first); cutover placement restore is also Linux-first
- RetroArch-on-Windows host parity (paths / joypad drivers) after Switch stream proof
- Windows host backends now follow the same `using` / CMake twin pattern as pads/media (`HostVirtualKeyboard`, `SaveProfilePaths`, `windows_*_resolve` / soft-keyboard / audio-sink). Linux reference implementations stay in place until a matching `Posix*` wrapper is introduced without behaviour change. Windows soft-keyboard typing uses EnumWindows + SendInput; audio parking mutes tracked emulator WASAPI sessions (speakers quiet while `wasapisrc` loopback continues).

## Save Profiles

The host keeps save data under a configurable save root (Settings → **Client save root**, or `host_runner --save-root`). The default root is `~/.local/share/archstreamer/saves` (Windows: under `%LOCALAPPDATA%\archstreamer\…`). Flatpak builds must use a path visible to the sandbox (home, or an explicit `flatpak override --filesystem=…:rw`).

Each username gets its own profile directory:

```text
<save-root>/<username>/saves
<save-root>/<username>/states
<save-root>/<username>/system   # RetroArch system_directory (BIOS / shared system files, per user)
<save-root>/<username>/credentials.json
```

### Credentials

Joining a session requires a non-empty password on `ClientHello`. Profiles without a
`credentials.json` yet get the default password `archstreamer` with `must_change=true`
(client is forced through a password change before play continues). New usernames are
created only when the host allows it (Settings **Allow new users** /
`host_runner --allow-new-users`); otherwise unknown users are rejected. The GUI Client
tab holds a session-only password (not persisted); Profile can change the password on
the host.

Switch emulators additionally keep per-user Yuzu/Ryujinx config and NAND under the same username tree, with optional shared title saves synced across profiles where configured.

New profiles start as a copy of a template, which is kept apart from the users:

```text
~/.local/share/archstreamer/templates/user
```

(Windows: `%LOCALAPPDATA%\archstreamer\templates\user`.) It is the same one for every save root. Older versions kept it in `<save-root>/template`; the host moves it when it starts. `template` stays reserved and cannot be used as a username.

When a username is seen for the first time, the host creates that user's profile by copying the contents of the template. RetroArch is then launched with `savefile_directory`, `savestate_directory`, and `system_directory` pointing at that user's profile.

## Seat Assignment

The host owns all RetroArch port assignment. Clients only request a player count.

Current rules:

- Up to two remote clients.
- Each remote client can request zero, one, or two players.
- Zero players means viewer-only.
- The host may reserve port 0 for a local player.
- Remote clients are assigned deterministically by `client_id`.

Example with host as player and two remote clients:

| Device | Local player | RetroArch port |
| --- | --- | --- |
| Host | 0 | 0 |
| Client 1 | 0 | 1 |
| Client 1 | 1 | 2 |
| Client 2 | 0 | 3 |

## GStreamer Direction

GStreamer stays outside of the controller input path. The TCP control channel negotiates whether a client wants media, then the host sends a `MediaEndpoint` packet before `SessionStarting`.

Video streaming is **enabled by default** on the host (`--video`; disable with `--no-video`):

```text
host_runner --video --video-dest <client-ip> --video-port <udp-port>
host_runner --no-video   # local Host Player / no RTP fanout
```

When video is enabled, capture depends on the emulator:

- **Switch (Ryujinx preferred / Yuzu):** headless **gamescope** (managed wrapper under `~/.local/share/archstreamer/gamescope/` preferred). `ARCHSTREAMER_GAMESCOPE_WINDOW=1` also opens a borderless nested window on this machine. The host captures gamescope’s PipeWire Video/Source (`pipewiresrc`), not `ximagesrc`. Gamescope accepts only one PipeWire consumer, so a second viewer cannot attach to that node. Nested clients must load **Gamescope WSI** (`ENABLE_GAMESCOPE_WSI` + `VK_ADD_IMPLICIT_LAYER_PATH`); without it, dual-NVIDIA setups often only allow present on the boot GPU (“Device lacks a present queue” on the other card). Ryujinx is preferred for LDN/link play; per-user profiles live under the save-root username tree.
- **RetroArch:** virtual X display + `ximagesrc` by default. `Xvfb` is preferred; `Xephyr` is the fallback. When a non-default NVIDIA GPU is selected for GL, **VirtualGL** (`vglrun`) renders via the real display’s PRIME providers while capture stays on `:99`. Nintendo DS (melonDS) uses Hybrid Top layout with OpenGL renderer so R2 swaps both panes cleanly.

Encode is H.264 on the GPU the session selected: NVENC only when that is an NVIDIA card, VA-API (`vah264enc`) for an AMD/Intel one, with `x264enc` as the fallback when the encoder is missing, fails to start, or dies mid-session. A session not on NVIDIA never touches it, and the fallback lasts for the rest of the session. It is packetized with `rtph264pay`, and fanned with `multiudpsink`. Each session slot runs **one** shared encode: the same RTP packets go to every video destination (seated players, viewers, and Watch-local).

Stream size and quality are negotiated independently via `ViewerHeartbeat`:

- `MediaStreamSize` — output height ladder (`Auto`, `540p`, `720p`, `1080p`, `1440p`)
- `MediaQualityTier` — bitrate/FPS ladder (`Auto` can step up/down from host health signals)

Only **seated players** (`requested_players > 0`) raise the session encode. The host takes a componentwise max of those players’ resolved `VideoEncodeSettings` (size, fps, bitrate, feel/queue). Viewers and Watch-local only receive that bitstream; their heartbeats update `wanted_*` for UI but never restage video.

Host capture resolution (GUI: Stream tab → Host capture resolution) sets the gamescope/Xvfb framebuffer. Scaling the stream to the client's requested height without matching capture height still letterboxes inside the encode.

When the player-driven ceiling changes, the host **hard-restarts** the shared pipeline on the same client UDP ports (brief gap for everyone on that slot). Legacy dual-URI cutover (`MediaVideoPending` / dedicated encode) is no longer used for quality/size changes.

Clients request video by default and can opt out with `session_client --no-video`. Stream size/quality can be set with `--stream-size` / quality options or the GUI Stream tab. If a `MediaEndpoint` is received, the client starts a GStreamer RTP/H.264 receiver and displays it through the platform sink (`ximagesink` / `d3d11videosink` / `autovideosink`).

Session launches use per-client fanout destinations on one shared encode. `--video-port` is the base UDP video port, `--audio-port` is the base UDP audio port, and each media client gets incremented ports. If `--video-dest` is omitted, the host sends media to each client's TCP peer address. If `--video-dest` is supplied, every stream uses that address with separate ports, which is useful for local multi-client testing on one machine.

Audio streaming is also **enabled by default** (`--audio`; disable with `--no-audio`):

```text
host_runner --audio --audio-source <source>
host_runner --no-audio
```

The first audio path captures a PulseAudio/PipeWire source with `pulsesrc`, encodes Opus with `opusenc`, packetizes with `rtpopuspay`, and fans the **same** RTP packets to every destination with `multiudpsink` (Watch locally on `127.0.0.1` plus remotes). One capture/encode per session slot — not one `pulsesrc` per client. If `--audio-source` is omitted on a streaming host (Viewer), the host creates a dedicated null sink (`archstreamer` or `archstreamer-N` for concurrent slots) and captures its `.monitor` so RetroArch audio does not play on the host speakers unless **Watch stream locally** is enabled. Host Player keeps the default sink for local speakers. The client receives `rtp+opus://` endpoints with `udpsrc`, `rtpopusdepay`, `opusdec`, and `autoaudiosink` / WASAPI.

Optional synced A/V mode runs video and audio in one GStreamer process so lip-sync survives stalls better; the GUI Stream tab can also request a mid-session A/V resync.

Current limitations:

- Ceiling changes hard-restart the shared encode (brief blackout); seamless session-wide staging is future work.
- Separate (non-synced) A/V streams rely on receiver buffering rather than a shared clock.
- Linux Qt can embed video via `VideoEmbedBridge` / in-process overlay when GStreamer libs are available; Windows still prefers a separate top-level sink. CLI/`session_client` may still open a standalone `gst-launch` (or equivalent) window as a fallback.

## Input Direction

Client controller polling should produce `ControllerState`, wrap it in `ControllerInput`, serialize it, and send it to the host. The host `InputRouter` maps `(client_id, local_player)` to a RetroArch port and updates the corresponding virtual gamepad.

This path is the same for a bare-metal client and a VM client. The client uses SDL2 GameController APIs; D-pad bits may also be filled from joystick hat 0 when a device only exposes a hat (for example virtio-evdev in a guest). The host Linux uinput pad emits face/D-pad buttons and stick axes, **only on change**, and RetroArch is bound to those button indices (D-pad = 11–14). Do not also bind hat axes on the virtual pad — that double-steps menus.

`session_client --input-port <port>` is the current integrated input sender. It receives the authoritative `client_id` and `SeatAssignment` from the host before sending controller packets, so it replaces the old UDP-only `input_client` probe.

Each `ControllerState` carries a monotonic `timestamp_us` captured when the client sampled the physical controller. The host tracks the last accepted timestamp per `(client_id, local_player)` and ignores older or duplicate input packets. Remote UDP input is drained on a dedicated host thread so session heartbeats cannot stall pads.

Client backends normalize controller input before transmission. Stick axes use signed `-32768..32767` values with a deadzone around center, so small Bluetooth/controller drift becomes zero. Triggers use unsigned `0..65535` values with a small lower deadzone. Clients send a packet only when controls change (after the first sample), while still polling at a high cadence.

Face buttons use a fixed NESW letter map on the wire (`A`=South, `B`=East, `X`=West, `Y`=North). Client-side **Controller mapping** (Game Options, per system family) remaps Select/Start/L/R/L2/R2/L3/R3 and optional **Swap NW** / **Swap SE** before send. Desktop and mobile share the same portable JSON (`controller_button_map.json`, see `shared/` and `common/controller_button_map.hpp`). Stick axes are never remapped (only stick-click bits). Remapped Fast-forward uses `EmulatorControl` on the control channel. The host stays a dumb relay for face bits.

On Linux, the virtual gamepad implementation uses `uinput`. RetroArch can then see each assigned player as a normal controller. The process needs permission to open `/dev/uinput`, which usually means a udev rule, running with elevated privileges during early testing, or adding the user to the relevant device-access group depending on the distro setup.

For local development, a udev rule like this can expose `/dev/uinput` to the `input` group:

```text
KERNEL=="uinput", GROUP="input", MODE="0660", OPTIONS+="static_node=uinput"
```

### Remoted keyboard (session-wide)

Clients may also send `KeyboardInput` on the same UDP input port (Space = hold fast-forward, F1 = menu, arrows/Enter/Esc for simple navigation). Pause is **not** remoted as a key — keyboard **P** sends `EmulatorControl` action `PauseToggle` (one-shot F5 / RA `PAUSE_TOGGLE`). Menu/failsafe may still send absolute pause On/Off. These controls are **session-scoped** via each slot’s `VirtualKeyboard` / `InputRouter`; a missing keyboard plug drops EmulatorControl for that slot only (it does not fall through to a sibling session).

**Pause vs fast-forward:** FF is a **level** (Space held while desired). Pause on stock melonDS/Ryujinx is a **toggle hotkey** (F5). Absolute On/Off over F5 desyncs (drawer open/close + P fighting each other). melonDS therefore uses `--archstreamer-ctrl` `PAUSE on|off|toggle` (`emuPause`/`emuUnpause`) for both drawer absolute pause and P toggle; F5 is only a fallback. Ryujinx still uses F5 until a similar absolute API exists.

Do not conflate two different DISPLAY concepts:

- **Host capture display** (e.g. Xvfb `:99`) — where RetroArch runs and where `VirtualKeyboard` injects XTest. Private to the host.
- **Gamescope nested Xwayland** (`:20+slot` when pinned) — Switch / melonDS under gamescope. This is the XTest target for pause/FF, **not** the PipeWire capture node and **not** the client present display.
- **Client present display** (Wayland and/or XWayland) — only where GStreamer paints the video window.

#### Gamescope XTest isolation (concurrent slots / firejail)

Each Lobby slot leases `ARCHSTREAMER_XTEST_DISPLAY=:20+N` and sets `ARCHSTREAMER_SESSION_ID`. After nested Xwayland is up, the host plugs `VirtualKeyboard` to that display (and re-pins the lease to whatever display actually appeared).

**Symptom that pause/FF never reach Ryujinx:** host log
`remoted keyboard (Space=FF) unavailable — could not open gamescope nested Xwayland with XTest`.
PipeWire video can still work. EmulatorControl is then silently dropped for that slot.

**Why firejail breaks a naive shared `:20`:** LDN wraps Ryujinx+gamescope in `firejail --net=…` (separate netns). Abstract `@/tmp/.X11-unix/XN` names are **per-netns**, so a jailed gamescope can claim Xwayland `:20` while the host melonDS session already owns filesystem `/tmp/.X11-unix/X20`. Host `XOpenDisplay(":20")` hits the wrong server; the jail’s server is unreachable by that path unless it also publishes a unique filesystem socket.

**Levers (independent — know which one you changed):**

| Lever | Path / knob | When it applies | Notes |
| --- | --- | --- | --- |
| Managed gamescope wrapper | `~/.local/share/archstreamer/gamescope/archstreamer-gamescope` | **Every new emulator/gamescope spawn** (no host rebuild/restart) | Reserves lower display numbers so nested Xwayland lands on `:20+N`. Uses abstract **bind without listen** (per netns) + X lock files. `listen()` on fake sockets hangs firejail gamescope before Vulkan; filesystem fake `XN` sockets starve siblings. |
| Host binary | `host_runner` / `archstreamer_gui` | Only after **rebuild and process restart** | Session lease map, VK candidate discovery (socket fds + Xwayland cmdline), `force` pause semantics, refusing host desktop `DISPLAY`. |
| Env pin | `ARCHSTREAMER_XTEST_DISPLAY` | Set by host per slot at launch | Hint for the wrapper; identity is `ARCHSTREAMER_SESSION_ID` → lease map. |
| Live check | Host log line | After gamescope PipeWire is up | Success: `Virtual keyboard ready on :21 (Ryujinx …)`. Failure: `remoted keyboard … unavailable`. Concurrent melonDS should stay on `:20`. |

If pause suddenly works after “only” relaunching the game with no host rebuild, the wrapper on disk was almost certainly updated — the running host keeps using old C++ until restarted, but each gamescope child re-reads the wrapper script.


Client key capture uses `RemotedKeyboardSource`:

1. **Evdev** (`/dev/input`) — primary on Linux/Flatpak; focus-independent (works while the video window has focus). Needs `--device=all`; prefer the user in the `input` group.
2. **Gui-focus** — lobby/Qt (or other GUI) pushes held remoted keys while the ArchStreamer window has focus.
3. **X11 keymap** — last resort for pure X11 clients (SPICE VMs); not useful for native Wayland `gtksink` focus.

`KeyboardPoller` is a thin helper that owns `make_default_remoted_keyboard_source()` and stamps sequence/timestamps for the wire. Flatpak clients should use `--socket=wayland` plus `--socket=x11` (XWayland available) and `--device=all`; see `deploy/flatpak/README.md`.

### Soft keyboard (pad OSK)

Some emulators (notably Ryujinx Avalonia swkbd) open a real text dialog on the capture display that cannot be typed with a gamepad alone. The host watches for a focused soft-keyboard dialog, publishes `SoftKeyboardRequest` on the control channel, and the client GUI opens a pad-driven on-screen keyboard. `SoftKeyboardResponse` carries the accepted text (or cancel); the host injects it into the dialog (clearing any seeded nickname first) — **XTest** on the Linux capture display, **SendInput** on Windows.

The watcher is session-scoped and re-arms after each dialog closes, so declining an in-game “is this name correct?” confirmation still prompts again. Closing a host-requested OSK raises the video sink window back to the foreground so the Qt GUI does not leave the game buried.

## Link / cable play

After mutual match through `LinkCoordinator`, `LinkCableBackend` can activate a
system-specific virtual link:

| Mode | Behavior |
| --- | --- |
| `LocalDualGb` | One RetroArch + DoubleCherryGB dual machines (experimental; needs `-DARCHSTREAMER_DEBUG_GB_LINK=ON`) |
| `GbaNetpacket` | Dual gpSP (or melonDS libretro fallback) session slots relaunch into localhost RetroArch netplay (default port 55435) |
| `SwitchLdnMitm` | Dual Ryujinx with ldn_mitm (Local Wireless) — no mid-session relaunch |
| `NdsMelonLan` | Dual standalone melonDS; Link arms LAN via patched `--archstreamer-ctrl` (no relaunch). See `third_party/melonds/README.md`. |

NDS prefers standalone melonDS when `/srv/emus/melonDS` (or managed/`ARCHSTREAMER_MELONDS`) is present; otherwise Link falls back to RetroArch melonds netplay relaunch.

## Concurrent sessions

A persistent **Lobby** (`include/host/lobby.hpp`) owns the control-port admit path on its own thread:

- **connected** bucket — catalog presence TCP clients
- **multiplayer** bucket — MP gather / reconnect-hold players
- **sessions** — live play via **SessionManager** (`session_id` keyed), each `ActiveSessionSlot` on its own thread

HostApp applies Lobby commands (`StartSession`, `EnqueueJoin`, `DestroySession`, …) through SessionManager every tick (`Lobby::apply_to_sessions` / `run_until_stop`). Links (matchmaking + cable allocation) live on the Lobby’s `HostSessionHub`, not buried in a single `SessionPlan`, so two SinglePlayer sessions (or cross-mode peers) can share a link.

Each session exposes a read-only `SessionStatusSnapshot` for diagnostics; a session may `request_destroy(reason)` for orchestrated teardown.

Multiplayer still uses one shared-emulator session at a time; SinglePlayer may run multiple concurrent slots (lease-bounded), alongside a Multiplayer game too. Every slot counts toward Max clients. While the lobby waits for Multiplayer players, a Singleplayer hello is handed back to the lobby (`gather_session_clients`' `divert_singleplayer`) instead of being refused, and ActiveSessionInfo requests get the real running sessions.

## GUI layout

The Qt GUI tabs are organized by concern:

- **Client** — connect/join, game picker, controllers, role/mode
- **Host** — ports, lobby mode, stream toggles, advertise
- **Stream** — client quality/size and A/V receive options; host capture resolution, GPU, renderer scales
- **Game Options** — per-family controller remaps + face-button swaps, pad OSK test button, per-game helpers
- **Profile** — usernames, Steam account, change password on host
- **Settings** — art/ROM/meta/save roots, allow new users, audio device refresh, lobby wait, log level

Host and client last-selected games are persisted independently.

## RetroArch Direction

The host launches RetroArch with an executable path, a libretro core path, and the selected content path. The current POSIX process implementation starts RetroArch as a child process and can terminate it when the session ends. Catalog scan already builds `HostedGame` records (display fields for clients plus local core/content paths for launch). Remaining host work is mostly platform parity (especially Windows RetroArch paths / joypad drivers) and link-cable coverage beyond GBA/Switch.
