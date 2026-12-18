# src/host/lobby

Lobby coordination implementation lives here.

This directory accepts control connections, gathers clients and runs the
concurrent lobby. Joining a running session is handled in `src/host/session/`.
