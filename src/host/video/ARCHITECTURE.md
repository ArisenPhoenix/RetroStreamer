# src/host/video Architecture

`src/host/video/` implements present surfaces and video capture/encode. It builds
as `archstreamer_video`, which may use `contracts`, `gst`, `audio` and `gpu`.

Xvfb/Xephyr startup waits until the Unix socket accepts a connection, not merely
until `/tmp/.X11-unix/Xn` exists, so `ximagesrc` does not race keymap compile.

In-process `ximagesrc` retries the same way PipeWire does, so a new RetroArch
session after a Switch/gamescope session can open `:99` once Xvfb is actually
accepting connections.

Property quoting differs by runner. In-process pipelines are one
`gst_parse_launch` string, so values use double quotes (`display-name=":99"`);
the parser leaves single quotes in the property and `XOpenDisplay` fails.
The gst-launch child builds argv tokens (`display-name=:99`) and must not wrap
simple values — gst-launch joins those tokens, then parse-launchs the result.

On Linux, outbound video has three layers:

- `video_pipeline.cpp` starts one encode and moves down to the next encoder when one
  fails. The ways an encode can run are in `gst_engine_pipelines.cpp` (worker process
  and in-process) and `gst_launch_pipeline.cpp`. Only these know about encoders.
- `gstreamer_video_fanout.cpp` decides which encodes a session needs and which client
  gets which, including staging a new quality before switching a client over.
- `gstreamer_media_server.cpp` joins video, audio and the virtual display.

`GStreamerMediaServer` remains the session-facing A/V facade. It owns
`MediaPlanConfig`; session fills that from `MediaConfig` and passes it to
`start()`. Audio encode lives in `src/host/audio/gstreamer_audio_fanout.cpp`.
Managed parse-launch and bus watching live in `src/host/video/gst/`
(`archstreamer_gst`). The fanout starts a `GstVideoGraph` (source + trunk
branch). Below-trunk clients get their own sample encode so the trunk pipeline
is not relaunched. Sessions spawn `archstreamer_gst_worker` (one process per
pipeline). `ARCHSTREAMER_VIDEO_PIPELINE=managed` keeps the in-process engine.
