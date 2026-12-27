# src/host/catalog Architecture

Implements `archstreamer_catalog`: catalog scanning and repair, the game metadata
store and its edit log, save management, and user credentials.

`save_manager.cpp` knows nothing about how any system stores its saves. Each way is
a `SaveStore` in its own file under `saves/`, which finds, lists, renames and deletes
a game's save and, where the emulator keeps its own copy, moves it there and back.
Switch is one, and the plain save files of RetroArch and melonDS are another. PS2 memory
cards and Dolphin (GameCube and Wii) are still the older `SaveFormat`, wrapped in
`save_store.cpp`.
To support another, derive from `SaveStore` and add it to `save_stores()`.

SQLite and the runtime cadence store are linked privately, so nothing above this
library gets them from here.
