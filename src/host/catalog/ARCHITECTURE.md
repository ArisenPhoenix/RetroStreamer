# src/host/catalog Architecture

Implements `archstreamer_catalog`: catalog scanning and repair, the game metadata
store and its edit log, save management, and user credentials.

`save_manager.cpp` knows nothing about how any system stores its saves. Each way is
a `SaveFormat` in its own file under `saves/`: Switch, PS2 memory cards, Dolphin
(GameCube and Wii) and plain save files (RetroArch, melonDS). To support another,
add a file there and list it in `kFormats`.

SQLite and the runtime cadence store are linked privately, so nothing above this
library gets them from here.
