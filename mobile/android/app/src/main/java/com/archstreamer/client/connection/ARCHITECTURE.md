# Android connection Package Architecture

`connection/` owns how this device reaches the host when it is away from home.

It holds the connection type and its settings, asks the separate WireGuard app to switch
tunnels, and runs the bundled `wstunnel` that carries WireGuard over TCP. WireGuard keeps
the keys. `net/` still makes every connection to the host; this package only decides which
address to use and makes sure it answers.

Direct is the default and must keep working when nothing here does. The design is in
`docs/connection-types-plan.md`.
