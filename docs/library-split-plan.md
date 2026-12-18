# Host library split plan

## Goal

Each part of the host becomes its own library that builds, links and can be
tested without the rest. Today almost everything under `src/host/` compiles into
one target, `archstreamer_host`, so any file can reach any other and a decision
made in one part can be quietly contradicted in another.

The GPU choice is the example that prompted this plan. The encoder, VirtualGL and
gamescope each decided for themselves which GPU to use, and gamescope fell back
to a hardcoded RTX 3060. They now all read one resolved `GpuTarget`. The split
should make that the normal way parts talk to each other.

This plan covers the host. Client libraries are covered by section 4 of
[client-cleanup-plan.md](client-cleanup-plan.md), and the same rules apply there.

## Where things stand (2026-12-18)

Already separate: `archstreamer_core`, `archstreamer_controller`,
`archstreamer_client`, `archstreamer_contracts`, `archstreamer_emulator_ipc`,
`archstreamer_gpu`, `archstreamer_audio`, `archstreamer_video`, `archstreamer_gst`
and its worker, `archstreamer_input`, `archstreamer_emulators`,
`archstreamer_catalog`, `archstreamer_admin`, `archstreamer_session`, `archstreamer_lobby`,
`archstreamer_pad_access`, and `runtime_cadence`.

`archstreamer_host` is now only `host_app`, which puts the parts together at
startup. `archstreamer_session` is the largest library, about 12,000 lines.

## Target libraries

All of them may use `archstreamer_core`. A library may use only what its row
lists. CMake names take the `archstreamer_` prefix.

| Library | Owns | May use | Files | Lines |
|---|---|---|---|---|
| `contracts` (exists) | The types passed between parts: `GpuTarget`, `PresentTarget`, `AudioTap`, launch environment, client info | none | 8 | 391 |
| `emulator_ipc` (exists) | Talking to a running emulator: RetroArch network commands, melonDS control client | none | 4 | 637 |
| `gst` (exists) | GStreamer graphs, encoder choice, worker process | none | 13 | 2,385 |
| `gpu` (exists) | GPU enumeration and the session GPU decision | `contracts` | 5 | 960 |
| `audio` (exists) | Audio taps and fan-out | `contracts`, `gst` | 10 | 1,721 |
| `video` (exists) | Virtual displays, capture, media server | `contracts`, `gst`, `audio`, `gpu` | 22 | 4,632 |
| `input` (exists) | Virtual pads, keyboard, pad isolation | `contracts`, `controller`, `emulator_ipc` | 32 | 6,489 |
| `emulators` (exists) | Emulator backends, config writers, process launch | `contracts`, `gpu`, `input`, `emulator_ipc` | 88 | 10,959 |
| `catalog` (exists) | Game catalog, game metadata, saves, user credentials | `contracts`, `emulators` | 17 | 7,232 |
| `admin` (exists) | What the GUI needs from a host: settings, GPU choices, host process control, live sessions, profile controls | everything above except `gst` and `emulator_ipc` | 13 | 1,939 |
| `session` (exists) | Running sessions, joining and reconnecting, launch assembly, stores | everything above | 56 | 12,032 |
| `lobby` (exists) | Accepting control connections, gathering clients | everything above | 6 | 892 |
| `host` (exists) | Startup | everything above | 2 | 735 |

[scripts/check_layers.py](../scripts/check_layers.py) holds the same table in
code and is the authority on which file belongs where. Run it with `-v` for
current line counts.

Each library gets its own folder under `src/host/` and `include/host/` when it is
created, so a file's path says which library owns it. Folders without a library of
their own belong to `session`.

## Rules

1. **Dependencies point one way.** If a lower library needs something from a
   higher one, pass it in as a value or move the shared type to `contracts`.
2. **`contracts` holds data, not behavior.** The exception is the small methods
   belonging to those types.
3. **One owner per decision.** A library that receives a `GpuTarget` uses it and
   does not look for a GPU again. If no choice was made, leave the setting unset
   and let the tool use its default. Never name particular hardware.
4. **Each library has a test or tool that links only that library.** A static
   library builds happily with missing symbols, so this is what proves the split.
5. **External dependencies are private.** X11, GStreamer and SQLite are linked
   only by the libraries that use them.
6. **Moves and behavior changes go in separate commits.**

## Phases

Each phase leaves the whole project working and can be merged alone. During
phases 2 to 5, `archstreamer_host` links the new libraries publicly, so the GUI,
tools and tests keep building unchanged.

### Phase 1: remove the wrong-way dependencies (done)

No new libraries. Ten dependencies were removed:

| Was | Now |
|---|---|
| Video used `slot_lock::display_number_free` from session | `x_display_number_free` in video; session calls down to it |
| Emulators used the stale X lock cleanup from session | `release_stale_x11_reservation_locks` sits with the orphan reaper |
| Listing saves read live sessions from the session store | The GUI passes live sessions to `record_live_user_games` before it lists saves |
| Six files used `ProcessEnvironment` methods defined in `hardware/` | Methods live in `src/host/contracts/` |
| Audio used `audio_launch_environment` defined in `hardware/` | Audio owns it, and video owns `capture_launch_environment` |

`contracts` also no longer declares functions that other parts implement. That
had hidden seven of the ten from the include check.

`check_layers.py` reports zero and runs in CTest as `library_layers`.

### Phase 2: `contracts`, `emulator_ipc`, `gpu` (done)

The GPU files moved from `hardware/` to `gpu/`, the RetroArch and melonDS control
clients from `console/` to `emulator_ipc/`, and `client_info.hpp` from `client/` to
`contracts/`. `process_environment_test`, `emulator_ipc_test` and
`gpu_selection_test` each link only the library they cover.

### Phase 3: `audio`, then `video` (done)

Removed the duplicate H.264 and PipeWire helpers from `gstreamer_media_server.cpp`
and gave the GStreamer element check its own header, `gst/gst_element.hpp`.
`audio_launch_environment_test` links only `archstreamer_audio`, and
`video_encoder_fallback_test` links only `archstreamer_video` and
`archstreamer_gst`. The check of the assembled launch environment is now
`launch_environment_test`. Host no longer links GStreamer itself.

Checked with real remote sessions of RetroArch (N64), Ryujinx and melonDS, the last
two running at the same time.

### Phase 4: `input`, then `emulators` (done)

`virtual/` became `input/`, taking the two host pad platform files with it. The
emulator files moved from `console/` to `emulators/`, which leaves only the
catalog and `launch_content` in `console/`. Only paths and includes changed.

`pad_isolation_test` and `uinput_probe` link only `archstreamer_input`, and
`switch_launch_guard_test` links only `archstreamer_emulators`. Host no longer
links X11 itself.

No live session was needed: every compiled function kept its name and size, and
each library links completely without the rest of the host.

### Phase 5: `catalog` (done)

The catalog, game metadata, save and credential files moved to `catalog/`. Only
paths and includes changed. `game_catalog_probe`, `asset_probe`,
`steam_art_import` and `catalog_repair` link only `archstreamer_catalog`.

### Phase 6: what remains in `host` (done)

Done:

- Lobby and session no longer include each other. The registry of running sessions
  and the join and reconnect code moved to `session/`, accepting a connection is
  `lobby/control_accept`, and each is its own library. `control_accept_test` links
  only `archstreamer_lobby`; the two older lobby tests and
  `launch_environment_test` link only `archstreamer_session` and the client.
- Removed `poll_active_session_joins`, which nothing called.
- `cadence_resource_lease` takes `MediaConfig` instead of the whole `HostAppConfig`.
- The GUI has one way into the host, `archstreamer_admin`. It links that instead of
  `archstreamer_host` and may include only `host/admin/` and `host/catalog/`, which
  `check_layers.py` now enforces for `src/gui`. `host_admin_test` links only
  `archstreamer_admin`.
- `control_monitor.cpp` (1,844 lines) is now only the control connections. Stream
  quality moved to `session/session_video_controller` and
  `client/session_video_ceiling`, and link requests to
  `session/session_link_requests`.
- `active_session_slot.cpp` (1,318 lines) is now starting, running and ending a
  session, at 815 lines. Startup helpers moved to `session/slot_launch`, joins and
  reconnects to `session/session_join_queue`, restarts for linked games to
  `session/session_link_relaunch`, and the touch area to
  `session/touch_area_tracker`.
- Touch is an optional device like the keyboard. `input/virtual_touchscreen` is the
  interface and `emulators/nds/melonds_touchscreen` the DS version, so sessions and
  the input router no longer know about melonDS touch.
- `save_manager.cpp` (1,517 lines) is now listing and deleting saves in general, at 220
  lines. Each way saves are stored is a `SaveFormat` in its own file under
  `catalog/saves/`, and user profiles moved to `catalog/save_users`.
  `save_manager_test` links only `archstreamer_catalog`.
- `gstreamer_media_server.cpp` (1,857 lines) is now joining video, audio and the
  virtual display, at 266 lines. Deciding who gets which encode moved to
  `video/gstreamer_video_fanout`, and starting one encode to `video/video_pipeline`
  and its runners.

## Checks for every phase

- The `library_layers` test passes.
- A Linux build with host, GUI and tests on, with all tests passing.
- A Linux build with the host off, and one without the GStreamer libraries.
- One build directory configured at a time. They share `_dependencies/`.
- A Windows build. The symbol check behind this plan covered Linux only, so
  expect a few Windows-only surprises in `video`, `input` and `emulators`.
  Not run yet for any phase, because the Windows machine is not available. When a
  Windows build fails, look first at files behind `WIN32` in the libraries moved
  since the last build that worked there.
- When code changes rather than only moving, one real session each of RetroArch,
  Switch and melonDS with a remote client. The tests do not cover a full session.
- The `ARCHITECTURE.md` of each folder whose ownership changed.

## Risks

- **Link order and hidden startup code.** Anything that registers itself through
  a static object can be dropped when it moves to a static library. Look for
  these before each move.
- **Compile definitions.** `ARCHSTREAMER_HAS_GST_LIBS` and similar must reach
  every library that tests them, or a feature disappears without an error.
