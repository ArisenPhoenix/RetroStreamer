# include/host/admin Architecture

`include/host/admin/` declares `archstreamer_admin`: everything a program needs to
configure and watch a host that runs as another process. The desktop GUI is the
main user; `host_runner` and the session code use the same files from the inside.

- `host_admin.hpp`: GPU choices, Switch emulator status, catalog scan, default save
  root and PS2 save sizes.
- `host_app_config.hpp`: the host's settings and their command-line form.
- `host_runner_process.hpp`: finding, stopping and killing `host_runner` processes.
- `save_active_sessions.hpp`: live sessions and connected clients, and requests to
  stop, disconnect or watch them.
- `cadence_session_events.hpp`: recording session events in Cadence.
- `user_controls_db.hpp`: controller mappings stored in a user's profile.

The GUI may include only this folder and `host/catalog/`. When it needs something
else from the host, add it to `host_admin.hpp` in the form the window shows it,
rather than exposing another library's header.

Nothing here may depend on `session`, `lobby` or `host`.
