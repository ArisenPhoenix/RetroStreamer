# include/host/client Architecture

`include/host/client/` defines how the host describes connected clients.

This bucket owns device capability hints, requested stream
quality/size, and adaptation signals reported by clients. It does not implement
desktop or Android UI behavior.

`session_video_ceiling.hpp` works out the one encode that satisfies every player and
what each client gets from it. `stream_adaptation.hpp` turns that into a plan.

Client identity (`ClientInfo`) is in `host/contracts/`.

Session, lobby, and media code should receive this information as a client
bucket instead of passing unrelated primitive fields.
