# include/host/gpu Architecture

Public headers of `archstreamer_gpu`, which may use only `contracts` and core.

`GpuSettings` is the user's choice, embedded in `HostAppConfig`.
`resolve_session_gpu_selection` turns it into a `SessionGpuSelection` holding a
`GpuTarget`. Everything that needs a GPU (encoder, VirtualGL, gamescope, the
emulator environment) reads that `GpuTarget` and does not look for a GPU again.

GPU PCI ids and DRM card lookup live here and reach other parts through
`GpuTarget`.
