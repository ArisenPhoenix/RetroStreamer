# include/host/emulators Architecture

Public headers of `archstreamer_emulators`, which may use only `contracts`, `gpu`,
`input`, `emulator_ipc` and core.

This library owns:

- emulator IR knobs (`EmulatorConfig` / `ResolutionSettings`);
- RetroArch process/config helpers (`RetroArchOverrideParams` lives with the
  config writer);
- standalone emulator descriptions;
- save-profile resolution and console-specific save handling;
- emulator process reaping (`emulator_orphan_reaper.hpp`) and the Linux process
  list behind it (`linux_process_snapshot.hpp`);
- system-specific subdirectories such as `switch/` and `nds/`.

It should not own session admission, active connection state, or present/audio
capture. Those belong in `lobby/`, `session/`, `video/`, and `audio/`. Sending
commands to an emulator that is already running belongs in `emulator_ipc/`.

Profile types stay in this library; backends merge `yuzu_launch_environment` /
`ryujinx_launch_environment` / `melonds_launch_environment` into
`EmulatorLaunchEnvRequest.profile_env` rather than putting those structs on
the contracts request.
