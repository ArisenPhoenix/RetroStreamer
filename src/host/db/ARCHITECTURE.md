# src/host/db Architecture

`src/host/db/` implements host persistence stores.

This code owns schema-backed reads/writes for active sessions, Cadence
tracking, and user control mappings. Game metadata lives in `src/host/catalog/`. Higher layers should use these
stores instead of embedding SQL or persistence details directly.
