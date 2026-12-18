# src/host/lobby Architecture

Implements `archstreamer_lobby`, the pre-session coordination. `control_accept.cpp`
answers a new control connection and `lobby.cpp` decides where it goes.

The lobby gathers clients, validates selected game/mode/player counts, handles
join/rejoin requests, and builds the handoff into active session launch.

It should not own emulator processes after launch; that responsibility belongs
to `src/host/session/`.
