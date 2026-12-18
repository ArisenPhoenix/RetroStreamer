# src/host Architecture

`src/host/` implements the host runtime.

The root implementation coordinates top-level flow. Concern-specific work belongs
in child directories:

- `contracts/`: methods of the shared contract types.
- `client/`: client stream policy and adaptation.
- `catalog/`: game catalog, game metadata, saves, and user credentials.
- `console/`: launch content resolution.
- `emulators/`: emulator backends, config, processes, and save profiles.
- `admin/`: settings, process control and live-session access for the GUI.
- `db/`: persistence stores.
- `video/`: present surfaces and video capture/encode.
- `audio/`: streaming audio taps.
- `emulator_ipc/`: commands to a running emulator.
- `gpu/`: GPU enumeration and the session GPU choice.
- `hardware/`: launch-env application, local controller bridge.
- `lobby/`: client gathering and join/rejoin admission.
- `session/`: active session lifecycle and runtime ownership.
- `user/`: user-facing sync helpers.
- `input/`: virtual peripherals and input routing.

New code should prefer passing `host/contracts/` types across these layers instead of
reconstructing ad hoc groups of primitive values.
