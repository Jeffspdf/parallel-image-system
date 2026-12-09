#include "test_service.hpp"
#include <future>
#include <map>
#include <set>
#include <sys/stat.h>

namespace {
using namespace test_service;

std::set<pid_t> pool(const std::string& admin,pid_t group,const std::set<pid_t>& retired={},
                     const std::string& busy_job={}) {
    const auto deadline=Clock::now()+15s;
    while (Clock::now()<deadline) {
        std::set<pid_t> pids;
        auto status=Json::parse(request("GET","/api/cluster/status",admin));
        for (const auto& w:status.at("workers").array()) {
            pid_t pid=w.at("pid").integer();
            if (retired.count(pid) || getpgid(pid)!=group) continue;
            if (!busy_job.empty() && (w.at("state").str()!="busy" ||
                "/api/jobs/"+std::to_string(w.at("job_id").integer())!=busy_job)) continue;
            pids.insert(pid);
        }
        if (pids.size()==4 && status.at("workers").array().size()==4) return pids;
        std::this_thread::sleep_for(10ms);
    }
    throw std::runtime_error("expected four matching live worker PIDs");
}

void check_priority(const Json& events,const std::string& path) {
    bool submitted=false;
    for (const auto& event:events.at("events").array()) {
        auto type=event.at("type").str();
        if (event.at("job_id").null()) continue;
        bool ours="/api/jobs/"+std::to_string(event.at("job_id").integer())==path;
        if (type=="JOB_SUBMIT" && ours) submitted=true;
        if (submitted && type=="DISPATCH") {
            require(ours,"first dispatch after high-priority submission was normal");
            return;
        }
    }
    throw std::runtime_error("missing high-priority dispatch");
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
            pool(admin,server,{api_victim,os_victim});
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

void concurrent_jobs(const fs::path& dir,const std::string& user1,const std::string& user2,
                     const std::string& bmp) {
    std::promise<void> start;
    auto gate=start.get_future().share();
    auto launch=[&](const std::string& token,const char* op) {
        return std::async(std::launch::async,[&,token,op] {
            gate.wait();
            return submit(token,"concurrent.bmp",op,"normal",2,30,bmp);
        });
    };
    auto a=launch(user1,"invert"), b=launch(user2,"blur");
    start.set_value();
    auto invert=a.get(), blur=b.get();
    require(invert!=blur,"concurrent submissions received the same job ID");
    auto compare=[&](const std::string& path,const std::string& token,const char* op) {
        wait_job(path,token);
        auto output=dir/(std::string(op)+".bmp");
        write_file(output,request("GET",path+"/result",token));
        verify(dir/"in1.bmp",output,op);
    };
    compare(invert,user1,"invert");
    compare(blur,user2,"blur");
}

void crash_recovery(Child& server,const fs::path& disk,const fs::path& dir,
                    const std::string& bmp,std::string& user,std::string& admin) {
    auto path=submit(user,"crash.bmp","invert","normal",4,600,bmp);
    auto detail=wait_job(path,user,2);
    auto completed=detail.at("job").at("completed_tiles").integer();
    require(completed>=2 && completed<16,"crash must interrupt a partially committed job");
    std::map<int,std::pair<std::string,std::string>> saved;
    for (const auto& tile:detail.at("tiles").array()) {
        if (tile.at("status").str()!="completed") continue;
        int id=tile.at("tile_id").integer();
        auto prefix=path+"/tiles/"+std::to_string(id);
        saved[id]={request("GET",prefix+"/history",user),request("GET",prefix+"/image",user)};
    }
    require(saved.size()==size_t(completed),"inconsistent completed tile count");
    auto last=Json::parse(request("GET",path,user));
    require(last.at("job").at("completed_tiles").integer()<16,"job finished before crash injection");
    server.crash();
    start_server(server,disk);
    user=login("user1","123456");
    admin=login("admin","admin123");
    wait_job(path,user);
    auto events=Json::parse(request("GET","/api/events?since_id=0",admin));
    bool resumed=false;
    for (const auto& e:events.at("events").array()) {
        if (e.at("type").str()!="DISPATCH" ||
            "/api/jobs/"+std::to_string(e.at("job_id").integer())!=path) continue;
        require(!saved.count(e.at("tile_id").integer()),"previously committed tile dispatched again");
        resumed=true;
    }
    require(resumed,"restart did not dispatch any missing tile");
    for (const auto& [id,prior]:saved) {
        auto prefix=path+"/tiles/"+std::to_string(id);
        require(request("GET",prefix+"/history",user)==prior.first &&
                request("GET",prefix+"/image",user)==prior.second,"committed history or image changed");
    }
    write_file(dir/"crash-result.bmp",request("GET",path+"/result",user));
    verify(dir/"in1.bmp",dir/"crash-result.bmp","invert");
}

int64_t mtime_ms(const std::string& path) {
    struct stat st{};
    if (::stat(path.c_str(),&st)<0) system_error("stat backup");
    return int64_t(st.st_mtim.tv_sec)*1000+st.st_mtim.tv_nsec/1000000;
}

void check_deletion(const std::string& path,const std::string& owner,const std::string& admin) {
    auto jobs=Json::parse(request("GET","/api/jobs",admin));
    std::set<int> remaining;
    int deleted_id=Json::parse(request("GET",path,owner)).at("job").at("job_id").integer();
    for (const auto& job:jobs.at("jobs").array())
        if (job.at("job_id").integer()!=deleted_id) remaining.insert(job.at("job_id").integer());
    auto stats=[&]{return Json::parse(request("GET","/api/cluster/status",admin)).at("fs_stats");};
    auto before=stats();
    auto response=Json::parse(request("DELETE",path,owner));
    require(response.at("deleted_job_id").integer()==deleted_id,"incorrect deleted ID");
    for (const auto suffix:{"","/result","/tiles/0/image","/tiles/0/history"})
        request("GET",path+suffix,owner,404);
    request("DELETE",path,owner,404);
    auto after=stats();
    require(after.at("free_blocks").number()>=before.at("free_blocks").number()+10,"job blocks not reclaimed");
    auto cleaned=Json::parse(request("POST","/api/jobs/cleanup",admin));
    require(!remaining.empty() && cleaned.at("deleted_count").number()==int64_t(remaining.size()),
            "incorrect cleanup count");
    for (const auto& id:cleaned.at("deleted_job_ids").array())
        require(remaining.erase(id.integer())==1,"unexpected cleanup ID");
    require(remaining.empty() && Json::parse(request("GET","/api/jobs",admin)).at("jobs").array().empty(),
            "cleanup left jobs behind");
    auto events=Json::parse(request("GET","/api/events?since_id=0",owner));
    for (const auto& e:events.at("events").array())
        if (e.at("type").str()=="JOB_DELETE" && e.at("job_id").integer()==deleted_id &&
            e.at("priority").str()=="normal") return;
    throw std::runtime_error("missing owner-visible JOB_DELETE event");
}

void snapshots(Child& server,const fs::path& disk,const std::string& user,const std::string& admin,
               const std::string& original,const std::string& output,const std::string& bmp) {
    const auto path=disk.string()+".bak";
    auto status=[&]{ return Json::parse(request("GET","/api/cluster/status",admin)); };
    auto before=status();
    require(before.at("policy").str()=="priority" && before.at("fs_stats").at("has_backup").dump()=="false"
            && before.at("fs_stats").at("backup_valid").dump()=="false"
            && before.at("fs_stats").at("backup_timestamp_ms").null()
            && before.at("fs_stats").at("backup_generation").null(),"initial cluster metadata");
    request("POST","/api/fs/backup",user,403);
    request("POST","/api/fs/restore",user,403);
    request("POST","/api/fs/restore",admin,404);
    write_file(path,"truncated");
    request("POST","/api/fs/restore",admin,400);
    auto count=Json::parse(request("GET","/api/jobs",admin)).at("jobs").array().size();
    auto backup=Json::parse(request("POST","/api/fs/backup",admin));
    auto gen=backup.at("generation").number();
    require(backup.at("backup_path").str()==path && backup.at("size_bytes").number()==67108864 &&
            fs::file_size(path)==67108864 && backup.at("timestamp_ms").number()>0,"backup response");
    auto stats=status().at("fs_stats");
    require(stats.at("generation").number()==gen && stats.at("has_backup").dump()=="true" &&
            stats.at("backup_valid").dump()=="true" && stats.at("backup_timestamp_ms").number()==mtime_ms(path) &&
            stats.at("backup_path").str()==path && stats.at("backup_generation").number()==gen,"backup status");
    auto late=submit(user,"rollback.bmp","blur","normal",4,1000,bmp);
    auto retired=pool(admin,server.pid(),{},late);
    // A rejected restore while all slots are busy must preserve the queue,
    // the original worker PIDs and the ability to complete queued tiles.
    std::fstream corrupt(path,std::ios::binary|std::ios::in|std::ios::out);
    corrupt.exceptions(std::ios::badbit|std::ios::failbit);
    corrupt.seekg(-1,std::ios::end);
    const char saved=char(corrupt.get());
    corrupt.seekp(-1,std::ios::end);
    corrupt.put(char(saved^1)).flush();
    auto damaged=status().at("fs_stats");
    require(damaged.at("has_backup").dump()=="true" && damaged.at("backup_valid").dump()=="false" &&
            damaged.at("backup_generation").null() && damaged.at("backup_timestamp_ms").number()==mtime_ms(path),
            "same-size corrupt backup reported incorrectly");
    request("POST","/api/fs/restore",admin,400);
    require(pool(admin,server.pid())==retired,"rejected restore replaced live workers");
    wait_job(late,user,5); // four initial tiles plus at least one formerly queued tile
    corrupt.seekp(-1,std::ios::end);
    corrupt.put(saved);
    corrupt.close();
    require(status().at("fs_stats").at("backup_valid").dump()=="true","repaired backup still invalid");
    auto restored=Json::parse(request("POST","/api/fs/restore",admin));
    require(restored.at("restored_from").str()==path && restored.at("generation").number()==gen &&
            restored.at("restored_jobs").number()==int64_t(count),"restore response");
    pool(admin,server.pid(),retired);
    request("GET",late,admin,404);
    auto job=Json::parse(request("GET",original,user));
    require(job.at("job").at("status").str()=="completed" && request("GET",original+"/result",user)==output,
            "rollback changed completed job");
    auto events=Json::parse(request("GET","/api/events?since_id=0",admin));
    bool backed=false,rolled_back=false;
    for (const auto& e:events.at("events").array()) {
        if (e.at("type").str()=="FS_BACKUP") backed=true;
        if (e.at("type").str()=="FS_RESTORE" && backed) rolled_back=true;
    }
    require(rolled_back,"missing backup/restore events");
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
    std::cout << "[1/10] Starting server on a private loopback port\n";
    start_server(server, disk);

    std::cout << "[2/10] Testing multi-user login and RBAC\n";
    auto user1 = login("user1", "123456");
    auto user2 = login("user2", "123456");
    auto admin = login("admin", "admin123");
    request("POST", "/api/workers/1/kill", user1, 403);
    const auto bmp1 = make_bmp(96, 64), bmp2 = make_bmp(64, 48);
    write_file(tmp.path / "in1.bmp", bmp1);
    write_file(tmp.path / "in2.bmp", bmp2);

    std::cout << "[3/10] Submitting normal blur and high grayscale jobs\n";
    auto normal = submit(user1, "normal_blur.bmp", "blur", "normal", 4, 350, bmp1);
    request("GET", normal, user2, 403);
    pool(admin,server.pid(),{},normal);
    request("DELETE",normal,user1,409);
    auto high = submit(user2, "high_gray.bmp", "grayscale", "high", 2, 150, bmp2);

    std::cout << "[4/10] Injecting faults and checking retry history\n";
    auto history = recover(server.pid(), admin, normal, high);

    std::cout << "[5/10] Verifying pixel-exact outputs\n";
    request("DELETE",normal,user2,403);
    request("POST","/api/jobs/cleanup",user1,403);
    auto out1 = request("GET", normal + "/result", user1);
    auto out2 = request("GET", high + "/result", user2);
    write_file(tmp.path / "out1.bmp", out1);
    write_file(tmp.path / "out2.bmp", out2);
    verify(tmp.path / "in1.bmp", tmp.path / "out1.bmp", "blur");
    verify(tmp.path / "in2.bmp", tmp.path / "out2.bmp", "grayscale");
    auto events = Json::parse(request("GET", "/api/events?since_id=0", admin));
    check_priority(events,high);
    Json log = Obj{{"sample_tile_history", history}, {"events", events.at("events")}};
    write_file("docs/fault_recovery_log.json", log.dump() + "\n");

    std::cout << "[6/10] Checking persistence across a clean restart\n";
    server.shutdown();
    start_server(server, disk);
    user1 = login("user1", "123456");
    require(request("GET", normal + "/result", user1) == out1, "persisted output.bmp differs after restart");
    user2=login("user2","123456");
    admin=login("admin","admin123");
    std::cout<<"[7/10] Concurrent user submissions and serial pixel checks\n";
    concurrent_jobs(tmp.path,user1,user2,bmp1);
    std::cout<<"[8/10] SIGKILL server, retain tile histories and finish missing tiles\n";
    crash_recovery(server,disk,tmp.path,bmp1,user1,admin);
    std::cout<<"[9/10] Online backup, busy-worker rollback and RBAC\n";
    snapshots(server,disk,user1,admin,normal,out1,bmp1);
    std::cout<<"[10/10] HTTP 507 for input + tiles + output exceeding available blocks\n";
    submit(user1,"too-large.bmp","invert","normal",4,0,make_bmp(2800,2800),507);
    require(request("GET",normal+"/result",user1)==out1,"HTTP 507 changed an existing job");
    check_deletion(normal,user1,admin);
    pool(admin,server.pid());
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
