# src/host/catalog Architecture

Implements `archstreamer_catalog`: catalog scanning and repair, the game metadata
store and its edit log, save management, and user credentials.

SQLite and the runtime cadence store are linked privately, so nothing above this
library gets them from here.
