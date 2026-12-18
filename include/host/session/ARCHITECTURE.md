# include/host/session Architecture

Public headers of `archstreamer_session`. The library also builds the folders only
sessions need: `client/`, `console/`, `db/`, `hardware/` and `user/`, and the launch
planner, link and pairing files at the root of `host/`. It must not include
`lobby/` or `host_app.hpp`.

This bucket owns:

- session launch plans and assembled launch state;
- active slot runtime and cleanup;
- backend preparation and emulator lifecycle interfaces;
- control monitoring and heartbeat handling;
- the registry of running sessions, and joining or reconnecting to one;
- reusable session state types.

It should receive validated lobby output and prepared host configuration, then
own the running session until teardown. Cross-concern data should be
`PresentTarget`, `GpuTarget`, `AudioTap`, `PadPlan`, and `EmulatorPlug` from
`host/contracts/`.

`launch_types.hpp` is the session compose header (launch environment, media
plan, participants, plug bind). Console backends live in `backend_state.hpp`
so including launch types does not pull Switch/melonDS. GPU selection,
device plans, and content/assets live in `gpu/`, `input/`, and
`console/` respectively; those APIs take module settings (`GpuSettings`,
`PadSettings`, `GameConfig` / `EmulatorConfig`) rather than `HostAppConfig`.
