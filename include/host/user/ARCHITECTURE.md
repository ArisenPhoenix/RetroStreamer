# include/host/user Architecture

`include/host/user/` defines user sync behavior.

This bucket owns user-facing sync operations. Credentials belong in
`host/catalog/`. Storage-backed user control tables live in `host/db/`; sync behavior
that chooses when to move data between devices belongs here.
