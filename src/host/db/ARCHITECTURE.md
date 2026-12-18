# src/host/db Architecture

`src/host/db/` implements host persistence stores.

This code owns Cadence session tracking and resource leases. Active sessions and
user control mappings live in `src/host/admin/`, and game metadata in
`src/host/catalog/`. Higher layers should use these stores instead of embedding SQL or persistence details directly.
