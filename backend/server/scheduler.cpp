#include "scheduler.hpp"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <fcntl.h>
#include <iostream>
#include <system_error>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

namespace pis {
static void syserr(const char* what) { throw std::system_error(errno,std::generic_category(),what); }
void Scheduler::event(const std::string& type,AttemptKey k,int pid,const std::string& message) {
    bool tile=k.attempt!=0;
    events_.push_back({Obj{{"event_id",events_.size()+1},{"timestamp_ms",now_ms()},{"type",type},
        {"job_id",k.job?Json(k.job):Json(nullptr)},{"tile_id",tile?Json(k.tile):Json(nullptr)},
        {"attempt_id",tile?Json(k.attempt):Json(nullptr)},{"worker_pid",pid?Json(pid):Json(nullptr)},
        {"priority",k.job?Json(jobs_.at(k.job).priority):Json(nullptr)},{"message",message}},
        k.job?jobs_.at(k.job).owner:""});
}
void Scheduler::spawn(Worker& w) {
    int pair[2];
    if (socketpair(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC,0,pair)<0) syserr("socketpair");
    // Only the parent's endpoint is nonblocking. No child-side C++ after fork.
    if (fcntl(pair[0],F_SETFL,O_NONBLOCK)<0) {
        int err=errno; close(pair[0]); close(pair[1]); errno=err; syserr("fcntl");
    }
    pid_t pid=fork();
    if (!pid) {
        close(pair[0]);
        if (pair[1]==STDIN_FILENO) {
            if (fcntl(STDIN_FILENO,F_SETFD,0)<0) _exit(126);
        } else {
            if (dup2(pair[1],STDIN_FILENO)<0) _exit(126);
            close(pair[1]);
        }
        execl("/proc/self/exe","server","--worker",static_cast<char*>(nullptr));
        _exit(127);
    }
    int err=errno;
    close(pair[1]);
    if (pid<0) { close(pair[0]); errno=err; syserr("fork"); }
    w.fd=pair[0]; w.pid=pid;
    event("WORKER_SPAWN",{},pid,"Spawned worker "+std::to_string(pid));
}
static void terminate(Worker& w) {
    if (w.pid>0 && !w.dying) {
        ::kill(w.pid,SIGKILL);
        w.dying=true;
    }
}
static void stop_and_wait(Worker& w) {
    if (!w.pid) return;
    terminate(w);
    while (waitpid(w.pid,nullptr,0)<0 && errno==EINTR) {}
}
Scheduler::Scheduler(SimFS& fs,int workers,std::string policy):fs_(fs),policy_(std::move(policy)),workers_(workers) {
    restore();
    try {
        for (auto& w:workers_) spawn(w);
        loop_=std::thread(&Scheduler::run,this);
    } catch (...) {
        for (auto& w:workers_) if (w.pid) { stop_and_wait(w); close(w.fd); }
        throw;
    }
}
Scheduler::~Scheduler() {
    {
        std::lock_guard<std::mutex> l(mutex_);
        stopping_=true; wake_.notify_one();
    }
    loop_.join();
    for (auto& w:workers_) terminate(w);
    for (auto& w:workers_) if (w.pid) {
        stop_and_wait(w);
        reap(w);
    }
}
void Scheduler::fail_job(Job& j,const std::exception& e) {
    std::cerr<<"job "<<j.id<<": "<<e.what()<<'\n';
    j.status="failed"; j.finished=now_ms(); j.source={};
    for (auto* queue:{&high_,&normal_})
        queue->erase(std::remove_if(queue->begin(),queue->end(),[&](auto k){return k.job==j.id;}),queue->end());
    for (auto& w:workers_) if (w.key.job==j.id) terminate(w);
    try { checkpoint(j); }
    catch (const std::exception& ex) { std::cerr<<"checkpoint: "<<ex.what()<<'\n'; }
}
void Scheduler::reap(Worker& w) {
    w.dying=true; // waitpid has released this PID. Never signal it again.
    auto k=w.key;
    event("WORKER_EXIT",k,w.pid,"Worker "+std::to_string(w.pid)+" exited");
    if (k.job) {
        Job& j=jobs_.at(k.job);
        Tile& t=j.tiles.at(k.tile);
        if (!t.done && t.running() && int(t.attempts.size())==k.attempt) {
            t.attempts.back().ended=now_ms();
            t.attempts.back().result="failed_killed";
            if (j.status!="failed") {
                enqueue(j,k.tile);
                event("REQUEUE",{k.job,k.tile,t.next()},0,"Tile returned to "+j.priority+" queue");
            }
            try { checkpoint(j); } catch (const std::exception& e) { fail_job(j,e); }
        }
    }
    close(w.fd); w=Worker{};
}
void Scheduler::dispatch(Worker& w) {
    auto& q=high_.empty()?normal_:high_;
    if (q.empty()) return;
    auto k=q.front(); q.pop_front();
    auto& j=jobs_.at(k.job);
    auto& t=j.tiles.at(k.tile);
    if (t.done || t.running() || t.next()!=k.attempt || j.status=="failed") return;
    w.key=k;
    t.attempts.push_back({w.pid,t.enqueued,now_ms(),0,"running"});
    j.status="running";
    try {
        checkpoint(j);
        w.tx=task_frame(k,j.source,j.rect(k.tile),operation(j.op),j.delay);
    } catch (const std::exception& e) { fail_job(j,e); return; }
    event("DISPATCH",k,w.pid,"Worker "+std::to_string(w.pid)+" picked tile "+std::to_string(k.tile)+
          " (attempt "+std::to_string(k.attempt)+")");
}
void Scheduler::accept_result(Worker& w) {
    auto k=w.key;
    const char* p=w.rx.data()+4;
    if (u32(p)!=unsigned(k.job) || u32(p+4)!=unsigned(k.tile) || u32(p+8)!=unsigned(k.attempt)) {
        terminate(w); return;
    }
    auto& j=jobs_.at(k.job);
    auto& t=j.tiles.at(k.tile);
    Bytes bmp=w.rx.substr(16);
    Rect r=j.rect(k.tile);
    try {
        auto image=decode_bmp(bmp);
        if (image.width!=r.w || image.height!=r.h) { terminate(w); return; }
    } catch (const std::invalid_argument&) { terminate(w); return; }
    if (!t.done && t.running() && int(t.attempts.size())==k.attempt && t.attempts.back().pid==w.pid) {
        try {
            fs_.write(j.tile_path(k.tile),bmp);
            t.done=true; ++j.completed;
            t.attempts.back().ended=now_ms(); t.attempts.back().result="completed";
            event("TILE_COMPLETE",k,w.pid,"Completed tile "+std::to_string(k.tile));
            if (j.completed==int(j.tiles.size())) finish(j);
            else checkpoint(j);
        } catch (const std::exception& e) { fail_job(j,e); }
    }
    if (!w.dying) { w.key={}; Bytes{}.swap(w.rx); w.sent=0; }
}
void Scheduler::exchange(Worker& w) {
    while (w.sent<w.tx.size()) {
        ssize_t n=send(w.fd,w.tx.data()+w.sent,w.tx.size()-w.sent,MSG_NOSIGNAL);
        if (n<0 && errno==EINTR) continue;
        if (n<0 && (errno==EAGAIN || errno==EWOULDBLOCK)) return;
        if (n<=0) { terminate(w); return; }
        w.sent+=n;
    }
    Bytes{}.swap(w.tx); w.sent=0;
    char buf[32768];
    for (;;) {
        ssize_t n=recv(w.fd,buf,sizeof(buf),0);
        if (n<0 && errno==EINTR) continue;
        if (n<0 && (errno==EAGAIN || errno==EWOULDBLOCK)) return;
        if (n<=0) { terminate(w); return; }
        w.rx.append(buf,n);
        if (w.rx.size()<4) continue;
        size_t size=u32(w.rx.data());
        if (size<12+54 || size>max_frame || w.rx.size()>size+4) { terminate(w); return; }
        if (w.rx.size()==size+4) { accept_result(w); return; }
    }
}
void Scheduler::run() {
    std::unique_lock<std::mutex> lock(mutex_);
    while (!stopping_) {
        for (auto& w:workers_) {
            if (w.pid && waitpid(w.pid,nullptr,WNOHANG)==w.pid) reap(w);
            if (!w.pid) {
                try { spawn(w); } catch (const std::system_error& e) { std::cerr<<e.what()<<'\n'; continue; }
            }
            if (w.dying) continue;
            if (!w.key.job) dispatch(w);
            if (w.key.job && !w.dying) exchange(w);
        }
        wake_.wait_for(lock,std::chrono::milliseconds(5));
    }
}
Json Scheduler::kill_worker(const User& u,int pid) {
    if (!u.admin()) throw HttpError(403,"forbidden");
    std::lock_guard<std::mutex> l(mutex_);
    for (auto& w:workers_) if (w.pid==pid && pid>0 && !w.dying) {
        if (::kill(pid,SIGKILL)<0) throw HttpError(404,"worker not found");
        w.dying=true; wake_.notify_one();
        return Obj{{"killed_pid",pid}};
    }
    throw HttpError(404,"worker not found");
}
Json Scheduler::backup(const User& u) {
    if (!u.admin()) throw HttpError(403,"forbidden");
    std::lock_guard<std::mutex> lock(mutex_);
    auto path=fs_.default_backup_path();
    auto gen=fs_.backup(path);
    event("FS_BACKUP",{},0,"Disk backup created");
    return Obj{{"backup_path",path},{"size_bytes",uint64_t(total_blocks)*block_size},
               {"generation",gen},{"timestamp_ms",events_.back().data.at("timestamp_ms")}};
}
Json Scheduler::restore_backup(const User& u) {
    if (!u.admin()) throw HttpError(403,"forbidden");
    std::lock_guard<std::mutex> lock(mutex_);
    auto path=fs_.default_backup_path();
    uint64_t gen;
    RecoveredJobs recovered;
    try {
        gen=fs_.restore_staged(path,[&](SimFS& staged) {
            try { recover_jobs(staged,recovered); }
            catch (const std::system_error& e) {
                if (e.code().value()==ENOENT || e.code().value()==ENOTDIR || e.code().value()==EISDIR)
                    throw std::invalid_argument("backup is missing required job files");
                throw;
            }
        },[&]() noexcept {
            for (auto& w:workers_) terminate(w);
            for (auto& w:workers_) if (w.pid) {
                stop_and_wait(w);
                close(w.fd);
                w=Worker{};
            }
            adopt_jobs(recovered);
            wake_.notify_one();
        });
    } catch (const std::system_error& e) {
        if (e.code().value()==ENOENT) throw HttpError(404,"backup not found");
        throw;
    }
    for (int id:recovered.finished) event("JOB_COMPLETE",{id,0,0},0,"Job completed");
    event("FS_RESTORE",{},0,"Disk backup restored");
    return Obj{{"restored_from",path},{"generation",gen},{"restored_jobs",jobs_.size()}};
}
Json Scheduler::cluster(const User& u) {
    if (!u.admin()) throw HttpError(403,"forbidden");
    std::lock_guard<std::mutex> l(mutex_);
    auto queue=[&](const auto& q) {
        Arr a;
        for (auto k:q) a.emplace_back(Obj{{"job_id",k.job},{"tile_id",k.tile},{"attempt_id",k.attempt},
                                          {"enqueued_at_ms",jobs_.at(k.job).tiles.at(k.tile).enqueued}});
        return a;
    };
    Arr workers;
    for (const auto& w:workers_) if (w.pid) {
        auto k=w.key;
        Obj data{{"pid",w.pid},{"state",k.job?"busy":"idle"},{"job_id",nullptr},
                 {"tile_id",nullptr},{"attempt_id",nullptr},{"started_at_ms",nullptr}};
        if (k.job) {
            data["job_id"]=k.job; data["tile_id"]=k.tile; data["attempt_id"]=k.attempt;
            data["started_at_ms"]=jobs_.at(k.job).tiles.at(k.tile).attempts.back().dispatched;
        }
        workers.emplace_back(std::move(data));
    }
    auto s=fs_.stats();
    Obj stats{{"disk_size_bytes",uint64_t(total_blocks)*block_size},{"free_blocks",s.free_blocks},
              {"total_blocks",total_blocks},{"cache_capacity",s.cache.capacity},{"cache_hits",s.cache.hits},
              {"cache_misses",s.cache.misses}};
    const auto path=fs_.default_backup_path();
    auto backup=fs_.inspect_backup_info(path);
    stats["generation"]=fs_.generation();
    stats["has_backup"]=backup.timestamp_ms.has_value();
    stats["backup_valid"]=backup.generation.has_value();
    stats["backup_timestamp_ms"]=backup.timestamp_ms?Json(*backup.timestamp_ms):Json(nullptr);
    stats["backup_path"]=path;
    stats["backup_generation"]=backup.generation?Json(*backup.generation):Json(nullptr);
    return Obj{{"policy",policy_},{"ready_queue",Obj{{"high",queue(high_)},{"normal",queue(normal_)}}},
               {"workers",std::move(workers)},{"fs_stats",std::move(stats)}};
}
Json Scheduler::events(const User& u,int64_t since) {
    std::lock_guard<std::mutex> l(mutex_);
    Arr a;
    for (size_t i=static_cast<size_t>(since);i<events_.size();++i) {
        const auto& e=events_[i];
        if (u.admin() || e.owner==u.name) a.push_back(e.data);
    }
    return Obj{{"events",std::move(a)}};
}
}
