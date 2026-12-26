# src/host/emulators Architecture

Implements `archstreamer_emulators`: finding, configuring, starting and stopping
the emulators.

This includes RetroArch process and config helpers, the Switch and Nintendo DS
backends, save-profile handling, standalone emulator resolution, reading and
unpacking archives with `7z` (`archive_tool.hpp`), and reaping
emulator processes left behind by an earlier host.

Session code calls into this library for emulator facts, then keeps runtime
ownership in `src/host/session/`.

`PosixRetroArchProcess::stop()` SIGTERMs the guest emulator (Ryujinx, Yuzu,
RetroArch, …) while gamescope/Xwayland is still up, then compositors, then
firejail. SIGKILL is last. That avoids Ryujinx aborting on a dead `:20` and
leaves Switch saves a few seconds to flush. After the tree is gone it drops
stale gamescope `/tmp/.Xn-lock` reservation files.
