# src/host/session Architecture

Implements the runtime part of `archstreamer_session`.

This includes launch assembly, backend preparation, active slot lifecycle,
control monitoring, media endpoint ownership, reconnect state, and teardown.

`host_session_hub.cpp` is the list of running sessions, and `live_session_join.cpp`
handles viewers and reconnecting players joining one.

While a session runs, `control_monitor.cpp` reads its control connections.
`session_video_controller.cpp` turns heartbeats into stream quality and hands
clients over to replacement encodes, using the planning in `host/client/`.
`session_link_requests.cpp` answers link-cable requests.

`active_session_slot.cpp` starts one session, runs its main loop and shuts it
down. The parts it calls have their own files:

- `slot_launch.cpp`: startup helpers, including `apply_slot_child_environment`,
  which hands the emulator its held pads and audio identity. Call it before every
  emulator start; without the pads the emulator gets no button presses.
- `session_join_queue.cpp`: late viewers and reconnecting players waiting to enter.
- `session_link_relaunch.cpp`: restarts the emulator when two players link games.
- `touch_area_tracker.cpp`: tells clients where the touch area is. It works with any
  `VirtualTouchscreen`; `make_session_touchscreen` in `backend_state.cpp` is the
  one place that picks which system's touchscreen a session gets.

The session layer is the runtime owner once play starts. It should receive
validated input from lobby and plug `host/contracts/` types into console, video,
audio, and virtual helpers. GPU selection returns `GpuTarget`; pad/device
plans and content resolution are called into those buckets rather than
implemented in `launch_types.cpp`.

`SessionManager::start_session` waits for the same user's previous slot to
finish when they switch games (or when that slot is already stopping), then
reaps leftover emulator tokens and stale X reservation locks before claiming a
new slot.
