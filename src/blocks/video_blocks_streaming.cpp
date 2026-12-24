// XBlox videoStream block - named in-process VideoStreamHost lifecycle.

#include "blocks/video_blocks.hpp"
#include "video/streaming/streaming_session.hpp"

#include "constants_server.hpp"
#include "logging/logger.h"
#include "process/system_browser.hpp"

#if defined(FEATURE_VIDEO) && FEATURE_VIDEO && defined(FEATURE_VIDEO_STREAM) && FEATURE_VIDEO_STREAM

#include "video_stream_host.hpp"

#include <httplib.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include "string/string_utils.hpp"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#endif

namespace media::xblox::blocks {

#if defined(FEATURE_VIDEO) && FEATURE_VIDEO && defined(FEATURE_VIDEO_STREAM) && FEATURE_VIDEO_STREAM

namespace {

using media::strutil::lower_ascii;

class VideoStreamInstance {
public:
    ~VideoStreamInstance() { stop(); }

    bool start(const std::string& input,
               const std::string& bind,
               int port,
               int fps,
               int bitrate_kbps,
               int mjpeg_quality,
               bool include_cursor,
               const std::string& token,
               const std::string& encoder,
               bool open,
               std::string& err)
    {
        if (running()) {
            err = "stream instance is already running";
            return false;
        }
        if (port <= 0) {
            err = "videoStream block requires a fixed positive port";
            return false;
        }

        input_ = input.empty() ? "screen:0" : input;
        bind_ = bind.empty() ? "127.0.0.1" : bind;
        port_ = port;
        fps_ = fps;
        bitrate_kbps_ = bitrate_kbps;
        mjpeg_quality_ = mjpeg_quality;
        include_cursor_ = include_cursor;
        encoder_ = encoder.empty() ? "auto" : encoder;

        media_cli::VideoStreamHostConfig cfg;
        cfg.input = input_;
        cfg.bind = bind_;
        cfg.port = port_;
        cfg.fps = fps_;
        cfg.bitrate_kbps = bitrate_kbps_;
        cfg.mjpeg_quality = mjpeg_quality_;
        cfg.include_cursor = include_cursor_;
        cfg.encoder = encoder_;
        cfg.token = token;
        cfg.require_stream_token = true;
        cfg.stream_id = "xblox";
        host_ = std::make_shared<media_cli::VideoStreamHost>(std::move(cfg));
        token_ = host_->status().value("token", std::string{});

        svr_ = std::make_unique<httplib::Server>();
        svr_->set_keep_alive_max_count(1);
        svr_->set_keep_alive_timeout(1);
        if (!svr_->bind_to_port(bind_.c_str(), port_)) {
            err = "could not bind " + bind_ + ":" + std::to_string(port_);
            host_.reset();
            svr_.reset();
            return false;
        }

        url_ = "http://" + pm::video::streaming::stream_url_host(bind_) + ":" + std::to_string(port_) + "/";
        host_->set_public_endpoint(url_, bind_, port_);
        const media_cli::VideoStreamStartResult started = host_->start();
        if (!started.ok) {
            err = started.error.empty() ? "capture open failed" : started.error;
            host_.reset();
            svr_.reset();
            return false;
        }

        svr_->set_pre_routing_handler([](const httplib::Request& req, httplib::Response& res) {
            res.set_header("Access-Control-Allow-Origin", "*");
            res.set_header("Access-Control-Allow-Headers", "Content-Type, Authorization, X-Requested-With, X-PM-Token");
            res.set_header("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
            if (req.method == "OPTIONS") {
                res.status = 204;
                return httplib::Server::HandlerResponse::Handled;
            }
            return httplib::Server::HandlerResponse::Unhandled;
        });
        host_->mount(*svr_);

        listen_ = std::thread([this] { (void)svr_->listen_after_bind(); });
        svr_->wait_until_ready();
        started_ = std::chrono::steady_clock::now();
        running_.store(true);

        if (open) {
            const std::string client_url = pm::video::streaming::stream_client_open_url(url_, token_, {});
            const auto open_result = pm::system_browser::open(
                client_url, pm::system_browser::Policy::TrustedAppBuilt);
            if (!open_result)
                logger::warn("videoStream: could not open " + client_url);
        }
        return true;
    }

    void stop()
    {
        running_.store(false);
        if (host_)
            host_->stop();
        if (svr_)
            svr_->stop();
        if (listen_.joinable())
            listen_.join();
        host_.reset();
        svr_.reset();
    }

    bool running() const
    {
        return running_.load() && host_ && host_->running();
    }

    nlohmann::json status_json() const
    {
        const long long uptime_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - started_).count();
        nlohmann::json status = host_ ? host_->status() : nlohmann::json::object();
        status["running"] = running();
        status["pid"] = current_pid();
        status["url"] = url_;
        status["statusUrl"] = url_.empty() ? std::string{} : url_ + "status";
        status["input"] = input_;
        status["bind"] = bind_;
        status["port"] = port_;
        status["fps"] = fps_;
        status["bitrateKbps"] = bitrate_kbps_;
        status["mjpegQuality"] = mjpeg_quality_;
        status["includeCursor"] = include_cursor_;
        status["encoder"] = encoder_;
        status["token"] = token_;
        status["uptimeMs"] = uptime_ms;
        return status;
    }

private:
    static long long current_pid()
    {
#if defined(_WIN32)
        return static_cast<long long>(::GetCurrentProcessId());
#else
        return 0;
#endif
    }

    std::shared_ptr<media_cli::VideoStreamHost> host_;
    std::unique_ptr<httplib::Server> svr_;
    std::thread listen_;
    std::atomic<bool> running_{false};
    std::chrono::steady_clock::time_point started_{std::chrono::steady_clock::now()};
    std::string input_;
    std::string bind_;
    int port_ = 0;
    int fps_ = 30;
    int bitrate_kbps_ = 8000;
    int mjpeg_quality_ = 85;
    bool include_cursor_ = true;
    std::string token_;
    std::string encoder_ = "auto";
    std::string url_;
};

std::mutex& stream_instances_mutex()
{
    static std::mutex mu;
    return mu;
}

std::unordered_map<std::string, std::shared_ptr<VideoStreamInstance>>& stream_instances()
{
    static std::unordered_map<std::string, std::shared_ptr<VideoStreamInstance>> instances;
    return instances;
}

} // namespace

BlockResult video_stream_block(BlockIO& io)
{
    const std::string kind_id = "videoStream";
    std::string action = lower_ascii(io.str("action", "Start"));
    if (action.empty()) action = "start";
    std::string instance_name = io.str("instance", "default");
    if (instance_name.empty())
        instance_name = "default";

    if (action == "stop") {
        std::shared_ptr<VideoStreamInstance> inst;
        {
            std::lock_guard<std::mutex> lk(stream_instances_mutex());
            auto it = stream_instances().find(instance_name);
            if (it != stream_instances().end()) {
                inst = it->second;
                stream_instances().erase(it);
            }
        }
        if (!inst) {
            io.warn(kind_id, "videoStream: no stream instance named '" + instance_name + "'")
              .set("instance", instance_name);
            return BlockResult::Ok;
        }
        const nlohmann::json before = inst->status_json();
        inst->stop();
        io.ok(kind_id, "stopped stream instance '" + instance_name + "'")
          .set("instance", instance_name)
          .payload(before)
          .result(Value::from_json(before), ParamKind::json_value);
        return BlockResult::Ok;
    }

    if (action == "status") {
        std::shared_ptr<VideoStreamInstance> inst;
        {
            std::lock_guard<std::mutex> lk(stream_instances_mutex());
            auto it = stream_instances().find(instance_name);
            if (it != stream_instances().end())
                inst = it->second;
        }
        nlohmann::json status = inst ? inst->status_json() : nlohmann::json{{"running", false}, {"instance", instance_name}};
        status["instance"] = instance_name;
        io.ok(kind_id, "stream status for '" + instance_name + "'")
          .payload(status)
          .result(Value::from_json(std::move(status)), ParamKind::json_value);
        return BlockResult::Ok;
    }

    if (action != "start") {
        io.error(kind_id, "videoStream: unknown action '" + action + "'", 1);
        return BlockResult::Error;
    }

    {
        std::lock_guard<std::mutex> lk(stream_instances_mutex());
        if (stream_instances().find(instance_name) != stream_instances().end()) {
            io.error(kind_id, "videoStream: stream instance already running: " + instance_name, 1)
              .set("instance", instance_name);
            return BlockResult::Error;
        }
    }

    auto inst = std::make_shared<VideoStreamInstance>();
    std::string err;
    std::string input = io.str("input", "screen:0");
    if (input.empty())
        input = "screen:0";
    std::string bind = io.str("bind", "127.0.0.1");
    if (bind.empty())
        bind = "127.0.0.1";
    const int port = static_cast<int>(io.i64("port", pm::video_stream_http_port()));
    const int fps = std::clamp(static_cast<int>(io.i64("fps", 30)), 1, 240);
    const int bitrate = std::max(1, static_cast<int>(io.i64("bitrateKbps", 8000)));
    const int quality = std::clamp(static_cast<int>(io.i64("mjpegQuality", 85)), 1, 100);
    const bool include_cursor = io.flag("includeCursor", true);
    const std::string token = io.str("token");
    std::string encoder = io.str("encoder", "auto");
    if (encoder.empty())
        encoder = "auto";
    const bool open = io.flag("open", false);

    if (!inst->start(input, bind, port, fps, bitrate, quality,
                     include_cursor, token, encoder, open, err)) {
        io.error(kind_id, "videoStream: " + err, 1)
          .set("instance", instance_name);
        return BlockResult::Error;
    }

    {
        std::lock_guard<std::mutex> lk(stream_instances_mutex());
        stream_instances()[instance_name] = inst;
    }

    nlohmann::json status = inst->status_json();
    status["instance"] = instance_name;
    io.ok(kind_id, "started stream instance '" + instance_name + "': " + status.value("url", std::string{}))
      .set("instance", instance_name)
      .set("url", status.value("url", std::string{}))
      .set("token", status.value("token", std::string{}))
      .payload(status)
      .result(Value::from_json(std::move(status)), ParamKind::json_value);
    return BlockResult::Ok;
}

#else

BlockResult video_stream_block(BlockIO& io)
{
    io.error("videoStream", "videoStream requires FEATURE_VIDEO_STREAM", 1);
    return BlockResult::Error;
}

#endif

} // namespace media::xblox::blocks
