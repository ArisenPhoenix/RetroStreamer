# include/host/catalog Architecture

Public headers of `archstreamer_catalog`, which may use only `contracts`,
`emulators` and core.

This library owns:

- game catalog scanning, repair, and settings (`GameConfig`);
- the game metadata store and its edit log;
- listing, copying and restoring saves (`save_manager.hpp`);
- user credentials.

It does not know about live sessions. Callers that list saves pass them in with
`record_live_user_games` first.
