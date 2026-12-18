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
`archstreamer_client`, `archstreamer_gst` and its worker,
`archstreamer_pad_access`, and `runtime_cadence`.

The rest is closer to separable than it looks. Assigning every host file to one
of the libraries below leaves **three includes** that point the wrong way. A
check of the symbols in a Linux build found **seven more files** that depend on
code in the wrong library without including it. All ten are listed in phase 1.

## Target libraries

All of them may use `archstreamer_core`. A library may use only what its row
lists. CMake names take the `archstreamer_` prefix.

| Library | Owns | May use | Files | Lines |
|---|---|---|---|---|
| `contracts` | The types passed between parts: `GpuTarget`, `PresentTarget`, `AudioTap`, launch environment, client info | none | 7 | 344 |
| `emulator_ipc` | Talking to a running emulator: RetroArch network commands, melonDS control client | none | 4 | 637 |
| `gst` (exists) | GStreamer graphs, encoder choice, worker process | none | 11 | 2,372 |
| `gpu` | GPU enumeration and the session GPU decision | `contracts` | 5 | 960 |
| `audio` | Audio taps and fan-out | `contracts`, `gst` | 7 | 1,615 |
| `video` | Virtual displays, capture, media server | `contracts`, `gst`, `audio`, `gpu` | 16 | 4,602 |
| `input` | Virtual pads, keyboard, pad isolation | `contracts`, `controller`, `emulator_ipc` | 32 | 6,489 |
| `emulators` | Emulator backends, config writers, process launch | `contracts`, `gpu`, `input`, `emulator_ipc` | 86 | 11,072 |
| `catalog` | Game catalog, game metadata, saves, user credentials | `contracts`, `emulators` | 17 | 7,206 |
| `host` | Sessions, lobby, control connection, startup | everything above | 71 | 15,694 |

[scripts/check_layers.py](../scripts/check_layers.py) holds the same table in
code and is the authority on which file belongs where. Run it with `-v` for
current line counts.

Files do not have to move folders to change library. A few are owned by a library
other than the one their path suggests, for example `retroarch_netcmd` under
`console/` belongs to `emulator_ipc`. Move them when the library is created.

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

### Phase 1: remove the wrong-way dependencies

No new libraries yet.

| Dependency | Change |
|---|---|
| `virtual_display.cpp` (video) uses `slot_lock::display_number_free` from session | Move that function into video. Session may call down to it. |
| `posix_retroarch_process.cpp` (emulators) uses `slot_lock::release_stale_x11_reservation_locks` from session | Move it next to the orphan reaper, which it already depends on. |
| `save_manager.cpp` (catalog) reads live sessions through `save_active_sessions` | Move the `ActiveSaveSession` struct to `save_manager.hpp` and have the caller pass the list to `list_save_games`. The GUI is the only caller. |
| `gpu_selection`, `linux_uinput_isolation`, `pad_plan`, and the melonDS, Ryujinx and Yuzu backends use `ProcessEnvironment` methods defined in `hardware/launch_environment.cpp` (six files) | Move the methods into a `contracts` source file. `build_emulator_launch_environment` stays in host. |

`streaming_audio_sink.cpp` also calls `audio_launch_environment`, which is
defined in `hardware/posix_launch_environment.cpp`. Move the audio function to
audio and the capture function to video, on both POSIX and Windows.

**Done when** `check_layers.py` reports zero and runs as a CTest test.

### Phase 2: `contracts`, `emulator_ipc`, `gpu`

Small libraries with few dependencies, which settle the CMake pattern for the
rest. **Done when** `gpu_selection_test` links only `archstreamer_gpu`.

### Phase 3: `audio`, then `video`

Remove the duplicate H.264 and PipeWire helpers from `gstreamer_media_server.cpp`
first; `gst` already has the versions in use. Audio uses a general GStreamer
element check that lives in the video pipeline header, so give it its own header.
**Done when** `video_encoder_fallback_test` links only `archstreamer_video` and
`archstreamer_gst`.

### Phase 4: `input`, then `emulators`

The largest move, but mostly CMake work once phase 1 is done. **Done when**
`pad_isolation_test` links only `archstreamer_input` and
`switch_launch_guard_test` links only `archstreamer_emulators`.

### Phase 5: `catalog`

This one has consumers waiting: the catalog tools currently link the whole host.
**Done when** `game_catalog_probe` and `catalog_repair` link only
`archstreamer_catalog`.

### Phase 6: what remains in `host`

Session and lobby include each other, and the startup code and session do too, so
they stay together until the earlier phases are finished. Then:

- Break the session and lobby cycle, and decide whether lobby becomes a library.
- Stop `cadence_resource_lease` from taking the whole `HostAppConfig`.
- Give the GUI a narrow host interface. It currently includes about 16 host
  headers directly.
- Split the largest files where a clear boundary exists: `control_monitor.cpp`
  and `active_session_slot.cpp` here, `save_manager.cpp` in catalog, and
  `gstreamer_media_server.cpp` in video.

## Checks for every phase

- `python3 scripts/check_layers.py` is no worse than before.
- A Linux build with host, GUI and tests on, with all tests passing.
- A Linux build with the host off.
- A Windows build. The symbol check behind this plan covered Linux only, so
  expect a few Windows-only surprises in `video`, `input` and `emulators`.
- For phases 3 and 4, one real session each of RetroArch, Switch and melonDS with
  a remote client. The tests do not cover a full session.
- The `ARCHITECTURE.md` of each folder whose ownership changed.

## Risks

- **Link order and hidden startup code.** Anything that registers itself through
  a static object can be dropped when it moves to a static library. Look for
  these before each move.
- **Compile definitions.** `ARCHSTREAMER_HAS_GST_LIBS` and similar must reach
  every library that tests them, or a feature disappears without an error.
- **Work in progress.** `emulators`, `input` and session have uncommitted changes
  on `dev`. Commit those before starting a phase that moves the same files.
