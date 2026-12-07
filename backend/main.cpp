#include "server/http.hpp"
#include <charconv>
#include <csignal>
#include <iostream>

namespace {
static_assert(std::atomic<bool>::is_always_lock_free);
std::atomic<bool> stopping{false};
void stop(int) { stopping.store(true,std::memory_order_relaxed); }
int number(const std::string& s) {
    int n;
    auto r=std::from_chars(s.data(),s.data()+s.size(),n);
    if (r.ec!=std::errc{} || r.ptr!=s.data()+s.size() || n<0) throw std::invalid_argument("invalid numeric option");
    return n;
}
}
int main(int argc,char** argv) {
    using namespace pis;
    if (argc==2 && std::string(argv[1])=="--worker") return worker_main();
    try {
        std::string disk="disk.img", bind_addr="127.0.0.1", policy="priority";
        int workers=4,port=8080,cache=256;
        for (int i=1;i<argc;++i) {
            std::string key=argv[i];
            if (++i>=argc) throw std::invalid_argument("missing value for "+key);
            if (key=="--disk") disk=argv[i];
            else if (key=="--bind") bind_addr=argv[i];
            else if (key=="--policy") policy=argv[i];
            else if (key=="--workers") workers=number(argv[i]);
            else if (key=="--port") port=number(argv[i]);
            else if (key=="--cache-capacity") cache=number(argv[i]);
            else throw std::invalid_argument("unknown option "+key);
        }
        if (workers<4) throw std::invalid_argument("--workers must be at least 4");
        if (policy!="fifo" && policy!="priority") throw std::invalid_argument("--policy must be priority or fifo");
        if (!port || port>65535) throw std::invalid_argument("--port must be between 1 and 65535");
        std::signal(SIGPIPE,SIG_IGN);
        struct sigaction action{};
        action.sa_handler=stop; sigemptyset(&action.sa_mask);
        sigaction(SIGINT,&action,nullptr); sigaction(SIGTERM,&action,nullptr);
        SimFS fs(disk,cache);
        Scheduler scheduler(fs,workers,policy);
        serve(scheduler,port,stopping,bind_addr);
    } catch (const std::exception& e) { std::cerr<<"server: "<<e.what()<<'\n'; return 1; }
}
