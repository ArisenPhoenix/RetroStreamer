# src/host/video/gst

GStreamer encode library and worker process.

`gst_video_engine.cpp` and `gst_element.cpp` are the only files that include `gst.h`.
`gst_element` is the plugin lookup that audio and video share.
`archstreamer_gst_worker` reads commands from stdin and writes events to stdout.
MediaServer spawns one worker per pipeline and keeps the gst pipeline id from
the Ready event. The worker writes that id to the runtime video record while
the pipeline is playing.
