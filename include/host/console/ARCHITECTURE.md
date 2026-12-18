# include/host/console Architecture

`include/host/console/` defines catalog and content boundaries.

This bucket owns:

- game catalog scanning, repair, and metadata (`GameConfig`);
- content/assets resolution (`launch_content.hpp`).

Emulator configuration and processes belong in `host/emulators/`.
