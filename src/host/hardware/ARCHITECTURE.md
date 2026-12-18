# src/host/hardware Architecture

`src/host/hardware/` implements physical-host adapters that do not belong to
video, audio, or peripherals.

This includes GPU enumeration, session GPU selection
(`gpu_selection.cpp` produces `GpuTarget` from `GpuDevice`), assembling the
emulator launch environment, and bridging a real local controller into the
virtual pad bus.

Video pipelines live in `src/host/video/`. Audio taps live in `src/host/audio/`.
`build_emulator_launch_environment` merges the layers built by
`audio_launch_environment` and `capture_launch_environment` with `request.gpu_env` and
`request.profile_env` — it does not include console profile types.
