#pragma once
#include "../server/json.hpp"
#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

namespace test_service {
using pis::Json;
using pis::Obj;
using namespace std::chrono_literals;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
inline int port = 0;
inline volatile std::sig_atomic_t interrupted = 0;
inline void on_signal(int) { interrupted = 1; }

inline void require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

[[noreturn]] inline void system_error(const char* operation) {
    throw std::system_error(errno, std::generic_category(), operation);
}

class TempDir {
public:
    fs::path path;
    TempDir() {
        std::string name = (fs::temp_directory_path() / "pis_e2e_XXXXXX").string();
        if (!mkdtemp(name.data())) system_error("mkdtemp");
        path = name;
    }
    ~TempDir() { std::error_code ec; fs::remove_all(path, ec); }
};

// Workers inherit the server's private process group. A forced stop reaches
// them even if the server can no longer run its normal shutdown handler.
class Child {
    pid_t pid_ = -1;
    int status_ = 0;
public:
    Child() = default;
    Child(const Child&) = delete;
    Child& operator=(const Child&) = delete;

    template<class Exec> void start(Exec exec) {
        require(pid_ == -1, "child already running");
        pid_ = fork();
        if (pid_ < 0) system_error("fork");
        if (pid_ == 0) {
            if (setpgid(0, 0) < 0) _exit(126);
            exec();
            _exit(127);
        }
        if (setpgid(pid_, pid_) < 0 && errno != EACCES && errno != ESRCH)
            system_error("setpgid");
    }

    pid_t pid() const { return pid_; }
    bool finished() {
        pid_t result;
        do { result = waitpid(pid_, &status_, WNOHANG); } while (result < 0 && errno == EINTR);
        if (result < 0) system_error("waitpid");
        if (!result) return false;
        if (!WIFEXITED(status_) || WEXITSTATUS(status_) != 0) kill(-pid_, SIGKILL);
        pid_ = -1;
        return true;
    }

    void wait_success(const std::string& name, Clock::time_point deadline) {
        while (!finished()) {
            require(!interrupted, "interrupted");
            require(Clock::now() < deadline, name + " timed out");
            std::this_thread::sleep_for(20ms);
        }
        require(WIFEXITED(status_) && WEXITSTATUS(status_) == 0, name + " failed");
    }

    void crash() {
        if (kill(pid_, SIGKILL) < 0) system_error("kill server");
        pid_t result;
        do { result = waitpid(pid_, &status_, 0); } while (result < 0 && errno == EINTR);
        if (result < 0) system_error("waitpid server");
        kill(-pid_, SIGKILL); // clean up any remaining children after the main process died
        pid_ = -1;
        require(WIFSIGNALED(status_) && WTERMSIG(status_) == SIGKILL, "server did not die by SIGKILL");
    }

    void shutdown() {
        if (kill(pid_, SIGTERM) < 0) system_error("terminate server");
        wait_success("server shutdown", Clock::now() + 10s);
    }

    ~Child() {
        if (pid_ <= 0) return;
        kill(pid_, SIGTERM);
        const auto deadline = Clock::now() + 5s;
        while (Clock::now() < deadline) {
            try { if (finished()) return; } catch (...) { break; }
            std::this_thread::sleep_for(20ms);
        }
        kill(-pid_, SIGKILL);
        kill(pid_, SIGKILL);
        while (waitpid(pid_, nullptr, 0) < 0 && errno == EINTR) {}
    }
};

struct Socket {
    int fd = socket(AF_INET, SOCK_STREAM|SOCK_CLOEXEC, 0);
    Socket() { if (fd < 0) system_error("socket"); }
    ~Socket() { close(fd); }
    void connect_local() {
        timeval timeout{15, 0};
        if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout) < 0 ||
            setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout) < 0)
            system_error("setsockopt");
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(port);
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof address) < 0)
            system_error("connect");
    }
};

inline std::string request(const std::string& method, const std::string& path, const std::string& token = {},
                    int expected = 200, const Json& body = {}) {
    require(!interrupted, "interrupted");
    Socket socket;
    socket.connect_local();
    std::string data = method + " " + path + " HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(port) + "\r\nConnection: close\r\n";
    if (!token.empty()) data += "Authorization: Bearer " + token + "\r\n";
    const auto payload = body.null() ? std::string() : body.dump();
    if (!body.null()) data += "Content-Type: application/json\r\n";
    data += "Content-Length: " + std::to_string(payload.size()) + "\r\n\r\n";
    const std::string_view parts[]{data,payload};
    for (auto part : parts) {
        for (std::size_t sent = 0; sent < part.size();) {
            auto n = send(socket.fd, part.data() + sent, part.size() - sent, MSG_NOSIGNAL);
            if (n < 0 && errno == EINTR && !interrupted) continue;
            if (n <= 0) system_error("send");
            sent += n;
        }
    }
    std::string reply;
    char buf[8192];
    for (;;) {
        auto n = recv(socket.fd, buf, sizeof buf, 0);
        if (n < 0 && errno == EINTR && !interrupted) continue;
        if (n < 0) system_error("recv");
        if (!n) break;
        reply.append(buf, n);
    }
    const auto split = reply.find("\r\n\r\n");
    require(split != reply.npos, path + ": incomplete HTTP response");
    std::istringstream headers(reply.substr(0, split));
    std::string version;
    int status = 0;
    require(bool(headers >> version >> status) && version == "HTTP/1.1", path + ": bad HTTP status");
    const auto result = reply.substr(split + 4);
    const std::string length = "\r\nContent-Length: " + std::to_string(result.size()) + "\r\n";
    require(reply.find(length) < split, path + ": invalid Content-Length");
    require(status == expected, method + " " + path + ": expected HTTP " + std::to_string(expected) +
            ", got " + std::to_string(status));
    return result;
}

inline std::string login(const char* name,const char* password);

inline void start_server(Child& server, const fs::path& disk, int workers = 4, const char* policy = nullptr) {
    // Keep the kernel-assigned listener open across exec. There is no
    // probe/close/rebind interval in which another benchmark can claim it.
    Socket listener;
    sockaddr_in address{};
    address.sin_family=AF_INET;
    address.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
    if (bind(listener.fd,reinterpret_cast<sockaddr*>(&address),sizeof(address))<0 ||
        listen(listener.fd,64)<0) system_error("listen on loopback");
    socklen_t length=sizeof(address);
    if (getsockname(listener.fd,reinterpret_cast<sockaddr*>(&address),&length)<0)
        system_error("discover test port");
    port=ntohs(address.sin_port);
    const auto port_arg=std::to_string(port),worker_arg=std::to_string(workers);
    server.start([&] {
        if (dup2(listener.fd,STDIN_FILENO)<0 || fcntl(STDIN_FILENO,F_SETFD,0)<0 ||
            setenv("PIS_TEST_LISTENER_STDIN","1",1)<0) _exit(126);
        execl("./build/server","server","--disk",disk.c_str(),"--workers",worker_arg.c_str(),
              "--port",port_arg.c_str(),"--cache-capacity","128",policy?"--policy":nullptr,
              policy,static_cast<char*>(nullptr));
    });
    require(!server.finished(),"server exited during startup");
    const auto token=login("admin","admin123");
    auto status=Json::parse(request("GET","/api/cluster/status",token));
    require(!server.finished(),"server exited during readiness check");
    require(status.at("fs_stats").at("backup_path").str()==disk.string()+".bak",
            "unexpected disk image at test endpoint");
}

inline void write_file(const fs::path& path, const std::string& data) {
    std::ofstream out(path, std::ios::binary);
    out.write(data.data(), data.size());
    out.close();
    require(bool(out), "cannot write " + path.string());
}

inline std::string make_bmp(int width, int height) {
    int stride = (3 * width + 3) & ~3;
    std::string bmp(54 + stride * height, '\0');
    auto put = [&](int offset, unsigned value, int bytes) {
        for (int i = 0; i < bytes; ++i) bmp[offset + i] = char(value >> (8 * i));
    };
    bmp[0] = 'B'; bmp[1] = 'M';
    put(2, bmp.size(), 4); put(10, 54, 4); put(14, 40, 4);
    put(18, width, 4); put(22, height, 4); put(26, 1, 2); put(28, 24, 2);
    put(34, stride * height, 4);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            auto pos = 54 + (height - 1 - y) * stride + 3 * x;
            bmp[pos] = char((x * 7 + y * 3) % 256);
            bmp[pos + 1] = char((x * 5 + y * 11) % 256);
            bmp[pos + 2] = char((x * 13 + y * 2) % 256);
        }
    }
    return bmp;
}

inline std::string base64(const std::string& bytes) {
    constexpr char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(4 * ((bytes.size() + 2) / 3));
    for (std::size_t i = 0; i < bytes.size(); i += 3) {
        unsigned bits = static_cast<unsigned char>(bytes[i]) << 16;
        if (i + 1 < bytes.size()) bits |= static_cast<unsigned char>(bytes[i + 1]) << 8;
        if (i + 2 < bytes.size()) bits |= static_cast<unsigned char>(bytes[i + 2]);
        out += alphabet[bits >> 18];
        out += alphabet[(bits >> 12) & 63];
        out += i + 1 < bytes.size() ? alphabet[(bits >> 6) & 63] : '=';
        out += i + 2 < bytes.size() ? alphabet[bits & 63] : '=';
    }
    return out;
}

inline std::string login(const char* name, const char* password) {
    Obj credentials{{"username", name}, {"password", password}};
    return Json::parse(request("POST", "/api/login", {}, 200, credentials)).at("token").str();
}

inline std::string submit(const std::string& token, const char* filename, const char* operation,
                   const char* priority, int grid, int delay, const std::string& bmp, int expected = 201) {
    Obj job{{"filename", filename}, {"operation", operation}, {"priority", priority},
            {"tile_rows", grid}, {"tile_cols", grid}, {"demo_delay_ms", delay}, {"image_base64", base64(bmp)}};
    auto reply = Json::parse(request("POST", "/api/jobs", token, expected, std::move(job)));
    if (expected != 201) return {};
    return "/api/jobs/" + std::to_string(reply.at("job_id").integer());
}


inline Json wait_job(const std::string& path, const std::string& token, int min_tiles = -1) {
    auto deadline = Clock::now() + 60s;
    while (Clock::now() < deadline) {
        auto detail = Json::parse(request("GET", path, token));
        const auto& job = detail.at("job");
        require(job.at("status").str() != "failed", path + " failed");
        if (job.at("status").str() == "completed" ||
            (min_tiles >= 0 && job.at("completed_tiles").integer() >= min_tiles)) return detail;
        std::this_thread::sleep_for(20ms);
    }
    throw std::runtime_error("timed out waiting for " + path);
}
}
