# Android ui/games Architecture

`ui/games/` owns Android game browsing and selection UI pieces.

It should consume catalog state from the view model and avoid owning network or
protocol behavior directly.

The Games pane rows are, in order: the Multiplayer switch, the filter field, then
Recents and one group per system. With Multiplayer on, the list keeps only games
with `supportsMultiplayer` and `maxPlayers >= 2` (the desktop client's rule), and
a start sends a Multiplayer hello that is still for one player: the phone is
never more than one seat, and the host waits for another client to pick the same
game. Reclaiming a held seat reuses the mode that seat was started in.
