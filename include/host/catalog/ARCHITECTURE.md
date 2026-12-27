# include/host/catalog Architecture

Public headers of `archstreamer_catalog`, which may use only `contracts`,
`emulators` and core.

This library owns:

- game catalog scanning, repair, and settings (`GameConfig`);
- recognising games in files and folders (`game_recognition.hpp`) and registering them
  (`game_import.hpp`);
- converting disc images to `.chd` (`disc_convert.hpp`);
- the game metadata store and its edit log;
- listing and deleting saves (`save_manager.hpp`), and the user profiles they belong
  to (`save_users.hpp`);
- user credentials.

It does not know about live sessions. Callers that list saves pass them in with
`record_live_user_games` first.
