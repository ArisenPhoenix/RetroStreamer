# src/host/user Architecture

`src/host/user/` implements user sync behavior.

This code handles user-facing sync orchestration. Credentials live in
`src/host/catalog/`. It may
call DB stores, but should keep schema details inside `src/host/db/`.
