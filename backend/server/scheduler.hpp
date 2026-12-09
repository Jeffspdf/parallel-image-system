#pragma once
#include "../fs/simfs.hpp"
#include "../worker/worker.hpp"
#include "json.hpp"
#include <condition_variable>
#include <deque>
#include <map>
#include <thread>
#include <sys/types.h>

namespace pis {
struct HttpError : std::runtime_error {
    int status;
    HttpError(int status,const std::string& message):runtime_error(message),status(status){}
};
struct User {
    std::string name;
    bool admin() const { return name=="admin"; }
};
struct Attempt {
    pid_t pid;
    int64_t enqueued,dispatched,ended;
    std::string result;
    Json json(int id) const;
};
struct Tile {
    bool done=false;
    int64_t enqueued=0;
    std::vector<Attempt> attempts;
    bool running() const { return !attempts.empty() && attempts.back().result=="running"; }
    int next() const { return int(attempts.size())+1; }
};
struct Job {
    int id=0,width=0,height=0,rows=0,cols=0,delay=0,completed=0;
    int64_t created=0,finished=0;
    std::string owner,filename,op,priority,status="queued";
    Image source{};
    std::vector<Tile> tiles;
    std::string path() const { return "/jobs/"+std::to_string(id); }
    std::string tile_path(int t) const { return path()+"/tiles/tile_"+std::to_string(t)+".bmp"; }
    Rect rect(int t) const { return tile_rect(width,height,rows,cols,t); }
    Json summary() const;
    Json detail(int t) const;
    Json history(int t) const;
};
struct Worker {
    pid_t pid=0;
    int fd=-1;
    AttemptKey key;
    bool dying=false;
    Bytes tx,rx;
    size_t sent=0;
};
class Scheduler {
    SimFS& fs_;
    const std::string policy_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::thread loop_;
    bool stopping_=false;
    int next_id_=1;
    std::map<int,Job> jobs_;
    std::vector<Worker> workers_;
    std::deque<AttemptKey> high_,normal_;
    struct Event { Json data; std::string owner; };
    std::vector<Event> events_;
    struct RecoveredJobs {
        std::map<int,Job> jobs;
        std::deque<AttemptKey> high,normal;
        std::vector<int> finished;
        int next_id=1;
    };
    void recover_jobs(SimFS&,RecoveredJobs&);
    void adopt_jobs(RecoveredJobs&) noexcept;
    void restore();
    void checkpoint(const Job&);
    void finish(Job&);
    void fail_job(Job&,const std::exception&);
    void enqueue(Job&,int);
    void event(const std::string&,AttemptKey,int,const std::string&);
    void run();
    void spawn(Worker&);
    void reap(Worker&);
    void dispatch(Worker&);
    void exchange(Worker&);
    void accept_result(Worker&);
    Job& access(const User&,int);
    void erase_job(Job&);
public:
    Scheduler(SimFS&,int workers,std::string policy="priority");
    ~Scheduler();
    Json submit(const User&,const Json&);
    Json jobs(const User&);
    Json delete_job(const User&,int,std::optional<int64_t> expected_created=std::nullopt);
    Json cleanup(const User&);
    Json detail(const User&,int);
    Json history(const User&,int,int);
    Bytes image(const User&,int,int); // tile -1 selects output
    Json cluster(const User&);
    Json events(const User&,int64_t since);
    Json kill_worker(const User&,int);
    Json backup(const User&);
    Json restore_backup(const User&);
};
int64_t now_ms();
}
