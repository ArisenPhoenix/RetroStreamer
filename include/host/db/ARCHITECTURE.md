# include/host/db Architecture

`include/host/db/` defines persistence boundaries for host-owned state.

This bucket owns Cadence session tracking and resource leases. Active sessions and
user control mappings belong in `host/admin/`, and game metadata in
`host/catalog/`. It should expose narrow store APIs and avoid
driving session flow directly.

Feature code may interpret persisted values, but the DB layer should remain the
place where schema-backed storage is created, read, migrated, and updated.
