# src/host/admin Architecture

Implements `archstreamer_admin`. See
[include/host/admin](../../../include/host/admin/ARCHITECTURE.md) for what it owns
and who may use it.

Finding `host_runner` processes reads `/proc` through
`host/emulators/linux_process_snapshot`, which the orphan cleanup also uses. The
Windows version finds none.
