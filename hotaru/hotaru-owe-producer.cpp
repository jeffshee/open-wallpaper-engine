// hotaru scene producer: renders a Wallpaper Engine scene offscreen with
// owe-renderer and streams dmabuf frames to hotaru over a unix socket.
//
// Frames:   SOCK_SEQPACKET socket (--socket PATH), little-endian packed
//           messages, fds via SCM_RIGHTS:
//             producer -> host  BIND  (per slot, once after init) + dmabuf fd
//             producer -> host  FRAME (slot just rendered) + optional sync fd
//             host -> producer  ACK   (slot consumed; gates the next frame,
//                                      see TripleSwapchain rotation note in
//                                      src/Vulkan/Vulkan.cppm)
// Control:  JSON lines on stdin, one object per line:
//             {"command":"play"} / {"command":"pause"}
//             {"command":"set_volume","value":0..100}
//             {"command":"set_muted","value":true|false}
//             {"command":"set_fps","value":N}
//             {"command":"set_fill_mode","value":"stretch"|"fit"|"crop"}
//             {"command":"mouse_move","x":0..1,"y":0..1}
//             {"command":"mouse_button","button":0|1|2,"down":true|false}
//             {"command":"set_user_property","key":K,"value":V}

#include <csignal>
#include <fcntl.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <poll.h>
#include <string>
#include <vector>

import rstd.cppstd;
import rstd.log;
import wescene.core;
import wescene.json;
import wescene.scene_wallpaper;
import wescene.utils;

using namespace rstd::prelude;
using namespace rstd::literals;

namespace {

struct Options {
    std::string socket_path;
    std::string pkg_path;
    std::string assets_dir;
    std::string cache_dir;
    uint16_t    width { 1920 };
    uint16_t    height { 1080 };
    uint32_t    fps { 60 };
};

bool parse_args(int argc, char** argv, Options& o) {
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        auto next = [&]() -> const char* { return i + 1 < argc ? argv[++i] : nullptr; };
        if (a == "--socket") {
            if (auto* v = next()) o.socket_path = v;
        } else if (a == "--path") {
            if (auto* v = next()) o.pkg_path = v;
        } else if (a == "--assets") {
            if (auto* v = next()) o.assets_dir = v;
        } else if (a == "--cache") {
            if (auto* v = next()) o.cache_dir = v;
        } else if (a == "--width") {
            if (auto* v = next()) o.width = static_cast<uint16_t>(std::stoul(v));
        } else if (a == "--height") {
            if (auto* v = next()) o.height = static_cast<uint16_t>(std::stoul(v));
        } else if (a == "--fps") {
            if (auto* v = next()) o.fps = static_cast<uint32_t>(std::stoul(v));
        } else {
            std::cerr << "unknown argument: " << a << "\n";
            return false;
        }
    }
    return ! o.socket_path.empty() && ! o.pkg_path.empty();
}

// --- wire encoding (little-endian, packed by hand) ---

void put_u32(std::vector<uint8_t>& b, uint32_t v) {
    for (int i = 0; i < 4; i++) b.push_back(static_cast<uint8_t>(v >> (8 * i)));
}
void put_u64(std::vector<uint8_t>& b, uint64_t v) {
    for (int i = 0; i < 8; i++) b.push_back(static_cast<uint8_t>(v >> (8 * i)));
}

constexpr uint32_t kTagBind  = 1;
constexpr uint32_t kTagFrame = 2;
constexpr uint32_t kTagAck   = 5;

bool send_msg(int sock, const std::vector<uint8_t>& payload, int fd) {
    msghdr  msg {};
    iovec   iov { const_cast<uint8_t*>(payload.data()), payload.size() };
    msg.msg_iov    = &iov;
    msg.msg_iovlen = 1;
    alignas(cmsghdr) char cbuf[CMSG_SPACE(sizeof(int))] {};
    if (fd >= 0) {
        msg.msg_control    = cbuf;
        msg.msg_controllen = sizeof(cbuf);
        cmsghdr* cm        = CMSG_FIRSTHDR(&msg);
        cm->cmsg_level     = SOL_SOCKET;
        cm->cmsg_type      = SCM_RIGHTS;
        cm->cmsg_len       = CMSG_LEN(sizeof(int));
        std::memcpy(CMSG_DATA(cm), &fd, sizeof(int));
    }
    return ::sendmsg(sock, &msg, MSG_NOSIGNAL) == static_cast<ssize_t>(payload.size());
}

bool send_bind(int sock, const owe::ExHandle& h) {
    std::vector<uint8_t> b;
    put_u32(b, kTagBind);
    put_u32(b, static_cast<uint32_t>(h.id().to_primitive()));
    put_u32(b, static_cast<uint32_t>(h.width.to_primitive()));
    put_u32(b, static_cast<uint32_t>(h.height.to_primitive()));
    put_u32(b, h.drm_fourcc);
    put_u64(b, h.drm_modifier);
    put_u64(b, static_cast<uint64_t>(h.size.to_primitive()));
    put_u64(b, static_cast<uint64_t>(h.plane0_offset));
    put_u32(b, h.plane0_stride);
    return send_msg(sock, b, h.fd);
}

bool send_frame(int sock, int slot, uint64_t serial, int sync_fd) {
    std::vector<uint8_t> b;
    put_u32(b, kTagFrame);
    put_u32(b, static_cast<uint32_t>(slot));
    put_u64(b, serial);
    bool ok = send_msg(sock, b, sync_fd);
    if (sync_fd >= 0) ::close(sync_fd);
    return ok;
}

// --- stdin JSON control ---

void apply_control(owe::SceneWallpaper& wp, const std::string& line) {
    auto parsed = owe::ParseJson(line);
    if (parsed.is_err()) {
        std::cerr << "control: invalid JSON: " << line << "\n";
        return;
    }
    auto obj = parsed.unwrap();
    if (! obj.is_object()) return;
    auto cmd_opt = obj.get("command"_str);
    if (cmd_opt.is_none() || ! (**cmd_opt).is_string()) return;
    auto cmd = rstd::cppstd::to_string(*(**cmd_opt).as_str());

    auto num = [&](auto key, double fallback) -> double {
        auto v = obj.get(key);
        if (v.is_none()) return fallback;
        auto d = (**v).as_f64();
        return d.is_some() ? static_cast<double>((*d).to_primitive()) : fallback;
    };
    auto boolean = [&](auto key, bool fallback) -> bool {
        auto v = obj.get(key);
        if (v.is_none()) return fallback;
        auto b = (**v).as_bool();
        return b.is_some() ? *b : fallback;
    };

    if (cmd == "play") {
        wp.play();
    } else if (cmd == "pause") {
        wp.pause();
    } else if (cmd == "set_volume") {
        wp.setVolume(static_cast<float>(num("value"_str, 100.0) / 100.0));
    } else if (cmd == "set_muted") {
        wp.setMuted(boolean("value"_str, false));
    } else if (cmd == "set_fps") {
        wp.setFps(static_cast<uint32_t>(num("value"_str, 60.0)));
    } else if (cmd == "set_fill_mode") {
        auto v = obj.get("value"_str);
        if (v.is_some() && (**v).is_string()) {
            auto s = rstd::cppstd::to_string(*(**v).as_str());
            if (s == "stretch") wp.setFillMode(owe::FillMode::STRETCH);
            else if (s == "fit") wp.setFillMode(owe::FillMode::ASPECTFIT);
            else wp.setFillMode(owe::FillMode::ASPECTCROP);
        }
    } else if (cmd == "mouse_move") {
        wp.mouseEnter(true);
        wp.mouseInput(num("x"_str, 0.5), num("y"_str, 0.5));
    } else if (cmd == "mouse_button") {
        // GLFW numbering: 0=left, 1=right, 2=middle (see mouseButton).
        wp.mouseButton(static_cast<int>(num("button"_str, 0.0)),
                       boolean("down"_str, false));
    } else if (cmd == "set_user_property") {
        auto key = obj.get("key"_str);
        auto val = obj.get("value"_str);
        if (key.is_some() && (**key).is_string() && val.is_some()) {
            wp.setUserPropertyJson(rstd::cppstd::to_string(*(**key).as_str()),
                                   (**val).clone());
        }
    } else {
        std::cerr << "control: unknown command: " << cmd << "\n";
    }
}

} // namespace

int main(int argc, char** argv) {
    static rstd::log::EnvLogger logger;
    rstd::log::set_logger(logger);
    rstd::log::set_max_level(logger.filter());

    Options opts;
    if (! parse_args(argc, argv, opts)) {
        std::cerr << "usage: hotaru-owe-producer --socket PATH --path PKG "
                     "[--assets DIR] [--cache DIR] [--width N] [--height N] [--fps N]\n";
        return 2;
    }

    // Die with hotaru, matching waywallen/scene_entry.cpp.
    ::prctl(PR_SET_PDEATHSIG, SIGTERM);

    int sock = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, opts.socket_path.c_str(), sizeof(addr.sun_path) - 1);
    if (::connect(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        std::cerr << "cannot connect to " << opts.socket_path << ": " << std::strerror(errno)
                  << "\n";
        return 1;
    }

    owe::SceneWallpaper wp;
    wp.init();

    owe::SceneWallpaperConfig config;
    config.source_pkg_path = opts.pkg_path;
    config.assets_dir      = opts.assets_dir;
    config.fps             = opts.fps;
    if (opts.cache_dir.empty()) {
        const char* xdg = std::getenv("XDG_CACHE_HOME");
        const char* home = std::getenv("HOME");
        config.cache_dir = xdg ? std::string(xdg) + "/hotaru/owe"
                               : std::string(home ? home : "/tmp") + "/.cache/hotaru/owe";
    } else {
        config.cache_dir = opts.cache_dir;
    }
    wp.configure(std::move(config));

    // Frame-ready wakeup: render thread -> poll loop.
    int wake[2];
    if (::pipe2(wake, O_CLOEXEC | O_NONBLOCK) != 0) return 1;

    owe::RenderInitInfo info;
    info.offscreen       = true;
    info.width           = opts.width;
    info.height          = opts.height;
    // No ex_swapchain_factory: the local 3-slot dmabuf swapchain.
    // No surface: offscreen needs none.
    info.surface_info.createSurfaceOp = [](VkInstance, VkSurfaceKHR*) { return VK_SUCCESS; };
    info.redraw_callback = [fd = wake[1]] {
        uint8_t one = 1;
        (void)!::write(fd, &one, 1);
    };
    wp.initVulkan(std::move(info));
    if (! wp.waitVulkanInited(15000)) {
        std::cerr << "vulkan init timed out\n";
        return 1;
    }

    auto* sw = wp.exSwapchain();
    for (auto* h : sw->snapshot_all_slots()) {
        if (h == nullptr) continue;
        if (! send_bind(sock, *h)) {
            std::cerr << "bind send failed\n";
            return 1;
        }
    }

    wp.play();

    // Main loop: pump frames (gated on host ACK) and control messages.
    uint64_t    serial { 0 };
    bool        ack_pending { false };
    std::string stdin_buf;
    pollfd      fds[3] = {
        { wake[0], POLLIN, 0 },
        { sock, POLLIN, 0 },
        { STDIN_FILENO, POLLIN, 0 },
    };

    auto pump_frame = [&] {
        if (ack_pending) return;
        owe::ExHandle* f = sw->eatFrame();
        if (f == nullptr) return;
        int slot = static_cast<int>(f->id().to_primitive());
        if (! send_frame(sock, slot, ++serial, wp.takeLastFrameSyncFd())) {
            std::cerr << "frame send failed; exiting\n";
            ::exit(1);
        }
        ack_pending = true;
    };

    for (;;) {
        if (::poll(fds, 3, -1) < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (fds[0].revents & POLLIN) {
            uint8_t drain[64];
            while (::read(wake[0], drain, sizeof(drain)) > 0) {}
            pump_frame();
        }
        if (fds[1].revents & POLLIN) {
            uint8_t buf[16];
            ssize_t n = ::recv(sock, buf, sizeof(buf), 0);
            if (n <= 0) break; // host gone
            if (n >= 8) {
                uint32_t tag;
                std::memcpy(&tag, buf, 4);
                if (tag == kTagAck) {
                    ack_pending = false;
                    pump_frame();
                }
            }
        }
        if (fds[1].revents & (POLLHUP | POLLERR)) break;
        if (fds[2].revents & POLLIN) {
            char buf[4096];
            ssize_t n = ::read(STDIN_FILENO, buf, sizeof(buf));
            if (n <= 0) break; // hotaru closed the pipe
            stdin_buf.append(buf, static_cast<size_t>(n));
            size_t nl;
            while ((nl = stdin_buf.find('\n')) != std::string::npos) {
                apply_control(wp, stdin_buf.substr(0, nl));
                stdin_buf.erase(0, nl + 1);
            }
        }
        if (fds[2].revents & POLLHUP) break;
    }
    return 0;
}
