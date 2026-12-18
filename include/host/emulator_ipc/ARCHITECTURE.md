# include/host/emulator_ipc Architecture

Public headers of `archstreamer_emulator_ipc`.

The library only sends commands and reads replies. Starting, configuring and
stopping emulators belongs in `host/emulators/`. It uses only `archstreamer_core`,
so input, emulators and session can all link it without depending on each other.
