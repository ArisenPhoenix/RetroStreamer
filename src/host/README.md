# src/host

Host implementation lives here.

The root contains top-level orchestration and cross-cutting host services.
Concern-specific implementation should live in child directories:

- `client/`: connected-client stream policy and adaptation.
- `console/`: game catalog and launch content.
- `emulators/`: emulator backends, config, and save profiles.
- `db/`: persistence implementations.
- `video/`: present surfaces and video pipelines.
- `audio/`: streaming audio taps.
- `hardware/`: GPU, launch-env application, local controller bridge.
- `lobby/`: lobby/session hub coordination.
- `session/`: active session lifecycle and runtime state.
- `user/`: user identity and sync behavior.
- `input/`: virtual peripherals and routing.
