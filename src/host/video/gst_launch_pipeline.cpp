#include "common/platform/default_platform.hpp"
#include "host/video/gst/gst_video_command.hpp"
#include "host/video/rtp_frame_pace_debug.hpp"
#include "host/video/video_pipeline_runners.hpp"

#include <algorithm>
#include <chrono>
#include <stdexcept>
#include <string_view>
#include <thread>

namespace archstreamer {
namespace {

// gst_parse_launch() description strings: only double quotes are stripped.
// Single quotes stay in the property (display-name=':99' → "':99'"), which
// makes ximagesrc's XOpenDisplay fail with "Could not open X display".
std::string gst_parse_quote(std::string_view value) {
    std::string quoted = "\"";
    for (const char ch : value) {
        if (ch == '\\' || ch == '"') {
            quoted.push_back('\\');
        }
        quoted.push_back(ch);
    }
    quoted.push_back('"');
    return quoted;
}

// gst-launch-1.0 argv: each key=value is already one exec token, then the
// tool joins tokens with spaces and calls gst_parse_launch. Leave simple
// values bare (display-name=:99). Quote only when the joined description
// would split the value. Never wrap with single quotes.
std::string gst_argv_property(std::string_view key, std::string_view value) {
    const bool needs_quotes = value.empty() ||
        std::any_of(value.begin(), value.end(), [](char ch) {
            return ch == ' ' || ch == '\t' || ch == '!' || ch == '"' || ch == '\\';
        });
    if (needs_quotes) {
        return std::string(key) + "=" + gst_parse_quote(value);
    }
    return std::string(key) + "=" + std::string(value);
}

/** TEMP: frame pacing debug — optional loopback RTP tee. */
std::vector<std::pair<std::string, std::uint16_t>> multiudp_clients_with_pace_tee(
    std::vector<std::pair<std::string, std::uint16_t>> clients,
    std::uint16_t encode_port) {
    if (auto tee = rtp_frame_pace_debug::ensure_tee(encode_port)) {
        clients.push_back(*tee);
    }
    return clients;
}

void apply_nvenc_environment_to_process(
    ChildProcess& process,
    std::vector<std::string> args,
    int nvenc_cuda_device_id,
    const std::optional<std::string>& stderr_path = std::nullopt) {
    process.start(
        std::move(args),
        nvenc_cuda_device_id >= 0
            ? std::vector<std::pair<std::string, std::string>>{
                  {"CUDA_DEVICE_ORDER", "PCI_BUS_ID"},
                  {"CUDA_VISIBLE_DEVICES", std::to_string(nvenc_cuda_device_id)},
              }
            : std::vector<std::pair<std::string, std::string>>{},
        nvenc_cuda_device_id >= 0
            ? std::vector<std::string>{
                  "__NV_PRIME_RENDER_OFFLOAD",
                  "__NV_PRIME_RENDER_OFFLOAD_PROVIDER",
                  "__GLX_VENDOR_LIBRARY_NAME",
                  "DRI_PRIME",
              }
            : std::vector<std::string>{},
        stderr_path);
}

void append_h264_branch_args(
    std::vector<std::string>& args,
    const VideoEncodeSettings& settings,
    const std::vector<std::pair<std::string, std::uint16_t>>& clients,
    const H264BranchOptions& options) {
    const int bitrate = settings.bitrate_kbps == 0 ? 1500 : settings.bitrate_kbps;
    const int framerate = settings.framerate == 0 ? 60 : static_cast<int>(settings.framerate);
    const int configured_key_int =
        settings.key_int_max == 0 ? framerate : static_cast<int>(settings.key_int_max);
    const int sixth_sec = std::max(5, framerate / 6);
    const int key_int_max = std::min(configured_key_int, sixth_sec);
    const int queue_buffers =
        settings.queue_buffers == 0 ? 1 : static_cast<int>(settings.queue_buffers);

    args.insert(args.end(), {
        "queue",
        "max-size-buffers=" + std::to_string(queue_buffers),
        "max-size-time=0",
        "max-size-bytes=0",
        "leaky=upstream",
        "!",
    });
    if (settings.width > 0 && settings.height > 0) {
        args.insert(args.end(), {
            "videoscale",
            "method=0",
            "!",
            "video/x-raw,width=" + std::to_string(settings.width) +
                ",height=" + std::to_string(settings.height),
            "!",
        });
    }
    args.insert(args.end(), {
        "videorate",
        "drop-only=true",
        "!",
        "video/x-raw,framerate=" + std::to_string(framerate) + "/1",
        "!",
    });
    if (options.encoder == GstVideoEncoder::Nvenc) {
        args.insert(args.end(), {
            "nvh264enc",
            "zerolatency=true",
            std::string("preset=") +
                (settings.nvenc_high_quality ? "low-latency-hq" : "low-latency-hp"),
            "strict-gop=true",
            "bitrate=" + std::to_string(bitrate),
            "gop-size=" + std::to_string(key_int_max),
            "!",
            "video/x-h264,profile=baseline,stream-format=byte-stream",
        });
    } else if (options.encoder == GstVideoEncoder::Vaapi) {
        args.insert(args.end(), {
            "vah264enc",
            "rate-control=cbr",
            "b-frames=0",
            "ref-frames=1",
            std::string("target-usage=") + (settings.nvenc_high_quality ? "4" : "7"),
            "bitrate=" + std::to_string(bitrate),
            "key-int-max=" + std::to_string(key_int_max),
            "!",
            "video/x-h264,profile=constrained-baseline,stream-format=byte-stream",
        });
    } else {
        args.insert(args.end(), {
            "x264enc",
            "tune=zerolatency",
            "speed-preset=ultrafast",
            "bitrate=" + std::to_string(bitrate),
            "key-int-max=" + std::to_string(key_int_max),
            "byte-stream=true",
            "bframes=0",
            "threads=1",
            gst_argv_property("option-string", "scenecut=40"),
            "!",
            "video/x-h264,profile=constrained-baseline,stream-format=byte-stream",
        });
    }
    if (gst_element_available("h264parse")) {
        args.insert(args.end(), {"!", "h264parse", "config-interval=-1"});
    }
    args.insert(args.end(), {
        "!",
        "rtph264pay",
        "mtu=1200",
        "config-interval=-1",
        "aggregate-mode=zero-latency",
        "pt=96",
        "!",
        "multiudpsink",
        "clients=" + multiudp_clients_arg(
            multiudp_clients_with_pace_tee(
                clients,
                clients.empty() ? 0 : clients.front().second)),
        "sync=false",
        "async=false",
    });
}

class ChildProcessVideoPipelineRunner final : public SharedVideoPipelineRunner {
public:
    void stop() override {
        process_.stop();
    }

    [[nodiscard]] bool running() const override {
        return process_.running();
    }

    bool start(
        const SharedVideoSource& source,
        const std::vector<SharedVideoBranch>& branches,
        const H264BranchOptions& options,
        const std::optional<std::string>& stderr_path = std::nullopt) {
        stop();
        auto args = std::vector<std::string>{"gst-launch-1.0", "-q"};
        if (source.kind == SharedVideoSource::Kind::PipeWire) {
            args.insert(args.end(), {
                "pipewiresrc",
                gst_argv_property("path", source.value),
                "do-timestamp=true",
                "!",
                "video/x-raw,format=BGRx",
                "!",
                "videoconvert",
            });
        } else {
            args.insert(args.end(), {
                "ximagesrc",
                gst_argv_property("display-name", source.value),
                "use-damage=false",
                "show-pointer=false",
                "do-timestamp=true",
                "!",
                "videoconvert",
            });
        }

        if (branches.size() == 1) {
            args.push_back("!");
            append_h264_branch_args(args, branches[0].settings, branches[0].clients, options);
        } else {
            args.insert(args.end(), {"!", "tee", "name=t"});
            for (const auto& branch : branches) {
                args.push_back("t.");
                args.push_back("!");
                append_h264_branch_args(args, branch.settings, branch.clients, options);
            }
        }

        apply_nvenc_environment_to_process(
            process_,
            std::move(args),
            options.nvenc_cuda_device_id,
            stderr_path);
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        if (!process_.running()) {
            throw std::runtime_error(
                source.kind == SharedVideoSource::Kind::PipeWire
                    ? "video capture pipeline exited immediately (need pipewiresrc, x264enc/nvh264enc, multiudpsink)"
                    : "video capture pipeline exited immediately (need Xvfb/Xephyr, ximagesrc, x264enc, multiudpsink)");
        }
        log_video_ladder(
            "gst-launch",
            source,
            branches,
            options);
        return true;
    }

private:
    ChildProcess process_;
};

} // namespace

std::unique_ptr<SharedVideoPipelineRunner> start_gst_launch_pipeline(
    const SharedVideoSource& source,
    const std::vector<SharedVideoBranch>& branches,
    const H264BranchOptions& options,
    const std::optional<std::string>& stderr_path) {
    auto child = std::make_unique<ChildProcessVideoPipelineRunner>();
    child->start(source, branches, options, stderr_path);
    return child;
}

} // namespace archstreamer
