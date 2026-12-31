# deploy

Deployment and installation tooling lives here.

This directory is for scripts that package ArchStreamer, install dependencies,
finish updates, or prepare target environments. Platform-specific packaging belongs
in the relevant child directory, such as `windows/` or `flatpak/`.

`controllers/` helps with Bluetooth controllers on Linux and is not part of ArchStreamer itself.

Runtime code should not depend on files in this directory.
