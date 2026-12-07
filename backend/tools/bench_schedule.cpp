#include "test_service.hpp"
#include <algorithm>
#include <array>
#include <deque>
#include <functional>
#include <iomanip>
#include <iostream>
#include <limits>
#include <queue>
#include <string>
#include <utility>
#include <vector>

namespace {
struct Job { int arrival; bool high; int tiles, service; };
constexpr std::array<Job, 6> jobs{{
    {0, false, 24, 80}, {20, false, 16, 60}, {50, true, 6, 40},
    {105, false, 12, 70}, {110, true, 8, 50}, {280, true, 4, 55}
}};

std::pair<double, double> simulate(std::size_t workers, bool priority) {
    using Completion = std::pair<int, std::size_t>; // time, job index
    std::priority_queue<Completion, std::vector<Completion>, std::greater<Completion>> busy;
    std::deque<std::size_t> high, normal;
    std::array<int, jobs.size()> first, last{};
    first.fill(-1);
    std::size_t arrival = 0;
    while (arrival < jobs.size() || !busy.empty()) {
        int now = arrival < jobs.size() ? jobs[arrival].arrival : std::numeric_limits<int>::max();
        if (!busy.empty()) now = std::min(now, busy.top().first);
        while (!busy.empty() && busy.top().first == now) {
            last[busy.top().second] = now;
            busy.pop();
        }
        while (arrival < jobs.size() && jobs[arrival].arrival == now) {
            auto& queue = priority && jobs[arrival].high ? high : normal;
            queue.insert(queue.end(), jobs[arrival].tiles, arrival);
            ++arrival;
        }
        while (busy.size() < workers && (!high.empty() || !normal.empty())) {
            auto& queue = high.empty() ? normal : high;
            auto job = queue.front();
            queue.pop_front();
            if (first[job] < 0) first[job] = now;
            busy.emplace(now + jobs[job].service, job);
        }
    }
    int wait = 0, turnaround = 0, high_count = 0, normal_count = 0;
    for (std::size_t i = 0; i < jobs.size(); ++i) {
        if (jobs[i].high) {
            wait += first[i] - jobs[i].arrival;
            ++high_count;
        } else {
            turnaround += last[i] - jobs[i].arrival;
            ++normal_count;
        }
    }
    return {double(wait) / high_count, double(turnaround) / normal_count};
}

std::pair<double,double> live_run(int workers,bool priority) {
    using namespace test_service;
    TempDir tmp;
    Child server;
    const char* policy=priority?"priority":"fifo";
    start_server(server,tmp.path/"disk.img",workers,policy);
    auto token=login("admin","admin123");
    auto status=Json::parse(request("GET","/api/cluster/status",token));
    require(status.at("policy").str()==policy && status.at("workers").array().size()==size_t(workers),
            "unexpected live server configuration");
    const auto bmp=make_bmp(96,64);
    std::vector<std::string> paths;
    const auto start=Clock::now();
    for (int i=0;i<4;++i) {
        std::this_thread::sleep_until(start+std::chrono::milliseconds(40*i));
        paths.push_back(submit(token,"bench.bmp","invert",i<2?"normal":"high",i<2?4:2,120,bmp));
    }
    for (const auto& path:paths) wait_job(path,token);
    auto events=Json::parse(request("GET","/api/events?since_id=0",token));
    std::map<int,int64_t> first_dispatch;
    for (const auto& e:events.at("events").array())
        if (e.at("type").str()=="DISPATCH")
            first_dispatch.emplace(e.at("job_id").integer(),e.at("timestamp_ms").number());
    int64_t wait=0,turnaround=0;
    for (const auto& path:paths) {
        auto detail=Json::parse(request("GET",path,token));
        const auto& job=detail.at("job");
        auto created=job.at("created_at_ms").number();
        if (job.at("priority").str()=="high")
            wait+=first_dispatch.at(job.at("job_id").integer())-created;
        else turnaround+=job.at("finished_at_ms").number()-created;
    }
    server.shutdown();
    return {wait/2.0,turnaround/2.0};
}
}

int main(int argc, char** argv) {
    std::string count = "4";
    bool live=false;
    const char* usage = "Usage: bench_schedule [--live] [--workers N]";
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--help" || arg == "-h") { std::cout << usage << '\n'; return 0; }
        if (arg == "--live") { live=true; continue; }
        if (arg == "--workers" && i + 1 < argc) count = argv[++i];
        else if (arg.rfind("--workers=", 0) == 0) count = arg.substr(10);
        else { std::cerr << usage << '\n'; return 2; }
        if (!count.empty() && count.front() == '+') count.erase(0, 1);
        if (count.empty() || count.find_first_not_of("0123456789") != count.npos ||
            count.find_first_not_of('0') == count.npos) {
            std::cerr << "--workers must be a positive integer\n";
            return 2;
        }
        count.erase(0, count.find_first_not_of('0'));
    }
    // No run can occupy more workers than the total number of tiles.
    int tiles = 0;
    for (const auto& job : jobs) tiles += job.tiles;
    try {
        const auto workers = !live && count.size() > std::to_string(tiles).size() ? tiles : std::stoi(count);
        if (live) {
            if (workers<4) throw std::invalid_argument("live server requires at least 4 workers");
            std::signal(SIGINT,test_service::on_signal);
            std::signal(SIGTERM,test_service::on_signal);
            std::filesystem::current_path(std::filesystem::canonical("/proc/self/exe").parent_path().parent_path());
        }
        std::cout << (live?"Live: ":"Simulation: ") << (live?4:jobs.size()) << " jobs, " << count << " workers\n"
                  << "policy     high mean wait (ms)    normal mean turnaround (ms)\n";
        for (bool priority : {false, true}) {
            auto [wait, turnaround] = live?live_run(workers,priority):simulate(workers,priority);
            std::cout << std::left << std::setw(8) << (priority ? "Priority" : "FIFO") << ' '
                      << std::fixed << std::setprecision(2) << std::right << std::setw(21) << wait
                      << ' ' << std::setw(30) << turnaround << '\n';
        }
    } catch (const std::exception& e) {
        std::cerr<<"bench_schedule: "<<e.what()<<'\n';
        return 1;
    }
}
