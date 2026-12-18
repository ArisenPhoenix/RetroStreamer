# src/host/console Architecture

`src/host/console/` implements the game catalog and content resolution.

This includes catalog scanning/repair and content/assets resolution
(`launch_content.cpp`). Emulator code lives in `src/host/emulators/`.

The catalog files are due to move into their own library; see
`docs/library-split-plan.md`.
