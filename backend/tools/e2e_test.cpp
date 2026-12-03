#include "../server/json.hpp"
#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {
using pis::Json;
using pis::Obj;
using namespace std::chrono_literals;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
constexpr int port = 18080;
volatile std::sig_atomic_t interrupted = 0;
void on_signal(int) { interrupted = 1; }

void require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

[[noreturn]] void system_error(const char* operation) {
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
    int fd = socket(AF_INET, SOCK_STREAM, 0);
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

std::string request(const std::string& method, const std::string& path, const std::string& token = {},
                    int expected = 200, const Json& body = {}) {
    require(!interrupted, "interrupted");
    Socket socket;
    socket.connect_local();
    std::string data = method + " " + path + " HTTP/1.1\r\nHost: 127.0.0.1:18080\r\nConnection: close\r\n";
    if (!token.empty()) data += "Authorization: Bearer " + token + "\r\n";
    const auto payload = body.null() ? std::string() : body.dump();
    if (!body.null()) data += "Content-Type: application/json\r\n";
    data += "Content-Length: " + std::to_string(payload.size()) + "\r\n\r\n" + payload;
    for (std::size_t sent = 0; sent < data.size();) {
        auto n = send(socket.fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR && !interrupted) continue;
        if (n <= 0) system_error("send");
        sent += n;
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

void start_server(Child& server, const fs::path& disk) {
    // Avoid running acceptance requests against an existing service on this port.
    try {
        Socket probe;
        probe.connect_local();
        throw std::runtime_error("port 18080 already in use");
    } catch (const std::system_error& e) {
        if (e.code().value() != ECONNREFUSED) throw;
    }
    server.start([&] {
        execl("./build/server", "server", "--disk", disk.c_str(), "--workers", "4", "--port",
              "18080", "--cache-capacity", "128", static_cast<char*>(nullptr));
    });
    const auto deadline = Clock::now() + 10s;
    while (Clock::now() < deadline) {
        require(!server.finished(), "server exited during startup");
        try { request("GET", "/"); return; }
        catch (const std::system_error& e) {
            if (e.code().value() != ECONNREFUSED) throw;
        }
        std::this_thread::sleep_for(150ms);
    }
    throw std::runtime_error("server startup timed out");
}

void write_file(const fs::path& path, const std::string& data) {
    std::ofstream out(path, std::ios::binary);
    out.write(data.data(), data.size());
    out.close();
    require(bool(out), "cannot write " + path.string());
}

std::string make_bmp(int width, int height) {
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

std::string base64(const std::string& bytes) {
    constexpr char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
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

std::string login(const char* name, const char* password) {
    Obj credentials{{"username", name}, {"password", password}};
    return Json::parse(request("POST", "/api/login", {}, 200, credentials)).at("token").str();
}

std::string submit(const std::string& token, const char* filename, const char* operation,
                   const char* priority, int grid, int delay, const std::string& bmp) {
    Obj job{{"filename", filename}, {"operation", operation}, {"priority", priority},
            {"tile_rows", grid}, {"tile_cols", grid}, {"demo_delay_ms", delay}, {"image_base64", base64(bmp)}};
    auto reply = Json::parse(request("POST", "/api/jobs", token, 201, job));
    return "/api/jobs/" + std::to_string(reply.at("job_id").integer());
}

Json recover(pid_t server, const std::string& admin, const std::string& normal, const std::string& high) {
    pid_t api_victim = 0, os_victim = 0;
    const auto deadline = Clock::now() + 30s;
    while (Clock::now() < deadline) {
        auto cluster = Json::parse(request("GET", "/api/cluster/status", admin));
        pid_t busy = 0;
        for (const auto& worker : cluster.at("workers").array()) {
            if (worker.at("state").str() != "busy") continue;
            pid_t pid = worker.at("pid").integer();
            if (pid > 1 && pid != api_victim && getpgid(pid) == server) { busy = pid; break; }
        }
        if (busy && !api_victim) {
            request("POST", "/api/workers/" + std::to_string(busy) + "/kill", admin);
            api_victim = busy;
            std::cout << "      Killed busy worker " << busy << " via Admin API\n";
            std::this_thread::sleep_for(250ms);
            continue;
        }
        if (busy && api_victim && !os_victim) {
            if (kill(busy, SIGKILL) < 0) system_error("kill busy worker");
            os_victim = busy;
            std::cout << "      Killed busy worker " << busy << " via OS SIGKILL\n";
        }
        const auto d1 = Json::parse(request("GET", normal, admin));
        const auto d2 = Json::parse(request("GET", high, admin));
        if (d1.at("job").at("status").str() == "completed" && d2.at("job").at("status").str() == "completed") {
            require(api_victim && os_victim, "both fault injection paths must trigger");
            for (auto detail : {&d1, &d2}) {
                for (const auto& tile : detail->at("tiles").array()) {
                    if (tile.at("retry_count").integer() <= 0) continue;
                    auto path = (detail == &d1 ? normal : high) + "/tiles/" +
                                std::to_string(tile.at("tile_id").integer()) + "/history";
                    auto history = Json::parse(request("GET", path, admin));
                    bool killed = false;
                    const auto& attempts = history.at("attempts").array();
                    for (const auto& attempt : attempts)
                        if (attempt.at("result").str() == "failed_killed") killed = true;
                    require(killed && attempts.back().at("result").str() == "completed",
                            "unexpected retry history: " + history.dump());
                    return history;
                }
            }
            throw std::runtime_error("expected at least one retried tile");
        }
        std::this_thread::sleep_for(200ms);
    }
    throw std::runtime_error("jobs did not complete in time");
}

void verify(const fs::path& input, const fs::path& output, const char* operation) {
    Child verifier;
    verifier.start([&] {
        execl("./build/verify_serial", "verify_serial", input.c_str(), output.c_str(),
              "--operation", operation, static_cast<char*>(nullptr));
    });
    verifier.wait_success("verify_serial", Clock::now() + 15s);
}

void run() {
    fs::current_path(fs::canonical("/proc/self/exe").parent_path().parent_path());
    if (!fs::exists("build/server") || !fs::exists("build/verify_serial")) {
        Child build;
        build.start([] { execlp("make", "make", "all", static_cast<char*>(nullptr)); });
        build.wait_success("make all", Clock::time_point::max());
    }
    TempDir tmp;
    const auto disk = tmp.path / "e2e_disk.img";
    Child server;
    std::cout << "[1/6] Starting server on port 18080\n";
    start_server(server, disk);

    std::cout << "[2/6] Testing multi-user login and RBAC\n";
    auto user1 = login("user1", "123456");
    auto user2 = login("user2", "123456");
    auto admin = login("admin", "admin123");
    request("POST", "/api/workers/1/kill", user1, 403);
    const auto bmp1 = make_bmp(96, 64), bmp2 = make_bmp(64, 48);
    write_file(tmp.path / "in1.bmp", bmp1);
    write_file(tmp.path / "in2.bmp", bmp2);

    std::cout << "[3/6] Submitting normal blur and high grayscale jobs\n";
    auto normal = submit(user1, "normal_blur.bmp", "blur", "normal", 4, 350, bmp1);
    request("GET", normal, user2, 403);
    std::this_thread::sleep_for(200ms);
    auto high = submit(user2, "high_gray.bmp", "grayscale", "high", 2, 150, bmp2);

    std::cout << "[4/6] Injecting faults and checking retry history\n";
    auto history = recover(server.pid(), admin, normal, high);

    std::cout << "[5/6] Verifying pixel-exact outputs\n";
    auto out1 = request("GET", normal + "/result", user1);
    auto out2 = request("GET", high + "/result", user2);
    write_file(tmp.path / "out1.bmp", out1);
    write_file(tmp.path / "out2.bmp", out2);
    verify(tmp.path / "in1.bmp", tmp.path / "out1.bmp", "blur");
    verify(tmp.path / "in2.bmp", tmp.path / "out2.bmp", "grayscale");
    auto events = Json::parse(request("GET", "/api/events?since_id=0", admin));
    Json log = Obj{{"sample_tile_history", history}, {"events", events.at("events")}};
    write_file("docs/fault_recovery_log.json", log.dump() + "\n");

    std::cout << "[6/6] Checking persistence across a clean restart\n";
    server.shutdown();
    start_server(server, disk);
    user1 = login("user1", "123456");
    require(request("GET", normal + "/result", user1) == out1, "persisted output.bmp differs after restart");
    server.shutdown();
}
}

int main() {
    struct sigaction action{};
    action.sa_handler = on_signal;
    sigemptyset(&action.sa_mask);
    sigaction(SIGINT, &action, nullptr);
    sigaction(SIGTERM, &action, nullptr);
    try {
        std::cout << std::unitbuf;
        run();
        std::cout << "ALL E2E ACCEPTANCE CHECKS PASSED!\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "e2e_test: " << e.what() << '\n';
        return 1;
    }
}
