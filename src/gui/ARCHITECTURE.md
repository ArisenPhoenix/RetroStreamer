# src/gui Architecture

`src/gui/` implements the Qt desktop GUI.

The GUI composes reusable host and client services into tabs, dialogs, settings,
update actions, video embedding, QR/form sync, and profile controls.

GUI code may own presentation state and widget wiring. Session protocol,
catalog, input, and host process behavior should stay in reusable libraries so
CLI and GUI flows remain aligned.

The GUI starts `host_runner` as a separate process. Its only way into host code is
`include/host/admin/` plus `include/host/catalog/`; the `library_layers` test fails
if it includes anything else from the host.
