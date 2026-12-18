# include/host/lobby Architecture

Public headers of `archstreamer_lobby`, the pre-session coordination. It may use
`session` and everything below it; nothing in `session` may include it.

The lobby receives client hellos/configuration, validates join intent, tracks
when enough players are present, handles join/rejoin admission, and hands a
coherent launch request to active session code.

Once the emulator is launched and seats are active, ownership moves to
`host/session/`.
