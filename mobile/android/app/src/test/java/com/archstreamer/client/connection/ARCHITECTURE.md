# Android connection Tests Architecture

This test package validates connection types, QR details, and the bundled `wstunnel`.

Tests here should protect Direct from any effect of the VPN types, and the wstunnel
secret from reaching a log or a command line.
