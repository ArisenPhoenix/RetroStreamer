# src/host/emulator_ipc Architecture

Implements `archstreamer_emulator_ipc`. Every call has a short timeout and reports
failure by return value, because the emulator may be loading or already gone.

The melonDS control socket is not implemented on Windows yet.
