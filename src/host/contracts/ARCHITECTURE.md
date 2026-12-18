# src/host/contracts Architecture

`src/host/contracts/` implements only the small methods that belong to the
contract types themselves. It depends on no other host directory.

Anything that decides or looks something up belongs to the part that owns it,
with its declaration in that part's headers.
