# src/host/gpu Architecture

Implements `archstreamer_gpu`. `gpu_select.cpp` enumerates `GpuDevice` entries from
the system, and `gpu_selection.cpp` produces the session's `GpuTarget`.

When a requested GPU is not present, warn and leave the target unset so each tool
uses its own default. Do not name particular hardware as a fallback.
