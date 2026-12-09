#include "scheduler.hpp"
#include "checkpoint.hpp"
#include <algorithm>
#include <charconv>
#include <chrono>
#include <cerrno>
#include <iostream>
#include <limits>
#include <system_error>

namespace pis {
int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}
static Json timestamp(int64_t n) { return n ? Json(n) : Json(nullptr); }
Json Attempt::json(int id) const {
    return Obj{{"attempt_id",id},{"worker_pid",pid},{"enqueued_at_ms",enqueued},
               {"dispatched_at_ms",dispatched},{"ended_at_ms",timestamp(ended)},{"result",result}};
}
Json Job::summary() const {
    return Obj{{"job_id",id},{"owner",owner},{"filename",filename},{"operation",op},{"priority",priority},
               {"status",status},{"width",width},{"height",height},{"tile_rows",rows},{"tile_cols",cols},
               {"total_tiles",tiles.size()},{"completed_tiles",completed},{"created_at_ms",created},
               {"finished_at_ms",timestamp(finished)}};
}
Json Job::detail(int id) const {
    const auto& t=tiles.at(id);
    auto r=rect(id);
    return Obj{{"tile_id",id},{"row",id/cols},{"col",id%cols},{"x",r.x},{"y",r.y},{"w",r.w},{"h",r.h},
               {"status",t.done?"completed":t.running()?"running":"pending"},
               {"retry_count",t.done || t.running() ? std::max(0,t.next()-2) : t.next()-1},
               {"current_pid",t.running()?Json(t.attempts.back().pid):Json(nullptr)},
               {"current_attempt_id",t.done || t.running()?t.next()-1:t.next()}};
}
Json Job::history(int id) const {
    Arr a;
    for (const auto& attempt:tiles.at(id).attempts) a.push_back(attempt.json(int(a.size())+1));
    return Obj{{"job_id",this->id},{"tile_id",id},{"attempts",std::move(a)}};
}
static Bytes base64(const std::string& s) {
    static const std::string alphabet="ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    static const auto lookup=[] {
        std::array<int,256> table{};
        table.fill(-1);
        for (size_t i=0;i<alphabet.size();++i) table[uint8_t(alphabet[i])]=i;
        return table;
    }();
    if (s.size()%4 || s.empty()) throw std::invalid_argument("invalid base64");
    Bytes out;
    out.reserve(s.size()/4*3);
    for (size_t i=0;i<s.size();i+=4) {
        int a=lookup[uint8_t(s[i])], b=lookup[uint8_t(s[i+1])];
        bool pad2=s[i+2]=='=',pad3=s[i+3]=='=';
        int c=pad2?0:lookup[uint8_t(s[i+2])],d=pad3?0:lookup[uint8_t(s[i+3])];
        if (a<0 || b<0 || c<0 || d<0 || (pad2 && !pad3) || ((pad2 || pad3) && i+4!=s.size()))
            throw std::invalid_argument("invalid base64");
        out+=char((a<<2)|(b>>4));
        if (!pad2) out+=char((b<<4)|(c>>2));
        if (!pad3) out+=char((c<<6)|d);
    }
    return out;
}
static uint64_t blocks(uint64_t bytes) { return (bytes+4091)/4092; }
static uint64_t bmp_size(int w,int h) { return 54+((uint64_t(w)*3+3)&~uint64_t(3))*h; }
struct Budget { uint64_t data=0,inodes=0; };
static Budget remaining(const Job& j) {
    Budget n{blocks(bmp_size(j.width,j.height)),1};
    uint64_t metadata=1024+6*j.filename.size();
    for (size_t i=0;i<j.tiles.size();++i) {
        const auto& t=j.tiles[i];
        metadata+=208*(t.attempts.size()+1)+32;
        if (t.done) continue;
        auto r=j.rect(i);
        n.data+=blocks(bmp_size(r.w,r.h)); ++n.inodes;
    }
    n.data+=2*blocks(metadata)+64;
    return n;
}
static void erase_tree(SimFS& fs,const std::string& path) {
    if (fs.stat(path).directory)
        for (const auto& n:fs.readdir(path)) erase_tree(fs,path+"/"+n);
    fs.remove(path);
}
static void write_checkpoint(SimFS& fs,const Job& j) {
    Arr history;
    for (const auto& t:j.tiles) {
        Arr a;
        for (const auto& v:t.attempts) a.emplace_back(Arr{v.pid,v.enqueued,v.dispatched,v.ended,v.result});
        history.emplace_back(std::move(a));
    }
    Json meta=Obj{{"job",j.summary()},{"demo_delay_ms",j.delay},{"history",std::move(history)}};
    fs.write(j.path()+"/meta.json",meta.dump());
}
void Scheduler::checkpoint(const Job& j) { write_checkpoint(fs_,j); }
static void enqueue_tile(Job& j,int t,std::deque<AttemptKey>& queue) {
    auto& tile=j.tiles.at(t);
    tile.enqueued=now_ms();
    queue.push_back({j.id,t,tile.next()});
}
void Scheduler::enqueue(Job& j,int t) {
    enqueue_tile(j,t,policy_=="priority" && j.priority=="high"?high_:normal_);
}
static void assemble(SimFS& fs,Job& j) {
    Image output{j.width,j.height,Bytes(size_t(j.width)*j.height*3,0)};
    for (size_t id=0;id<j.tiles.size();++id)
        paste(output,j.rect(id),decode_bmp(fs.read(j.tile_path(id))));
    fs.write(j.path()+"/output.bmp",encode_bmp(output));
    j.status="completed"; j.finished=now_ms();
    write_checkpoint(fs,j);
    j.source={};
}
void Scheduler::finish(Job& j) {
    assemble(fs_,j);
    event("JOB_COMPLETE",{j.id,0,0},0,"Job completed");
}
void Scheduler::recover_jobs(SimFS& fs,RecoveredJobs& state) {
    auto roots=fs.readdir("/");
    if (std::find(roots.begin(),roots.end(),"jobs")==roots.end()) fs.mkdir("/jobs");
    if (std::find(roots.begin(),roots.end(),"next_job_id")!=roots.end()) {
        auto raw_id=fs.read("/next_job_id");
        int persisted=0;
        auto parsed=std::from_chars(raw_id.data(),raw_id.data()+raw_id.size(),persisted);
        if (parsed.ec==std::errc{} && parsed.ptr==raw_id.data()+raw_id.size() && persisted>1)
            state.next_id=std::max(state.next_id,persisted);
    }
    for (const auto& name:fs.readdir("/jobs")) {
        std::string path="/jobs/"+name;
        Bytes raw;
        try { raw=fs.read(path+"/meta.json"); }
        catch (const std::system_error& e) {
            if (e.code().value()!=ENOENT) throw;
            erase_tree(fs,path); continue; // submission interrupted before publishing meta.json
        }
        Job j=decode_checkpoint(raw,name);
        bool terminal=j.status=="completed" || j.status=="failed";
        for (size_t i=0;i<j.tiles.size();++i) {
            auto& t=j.tiles[i];
            if (t.running()) {
                // The tile's own atomic commit can precede the metadata checkpoint.
                try { fs.stat(j.tile_path(i)); t.done=true; }
                catch (const std::system_error& e) { if (e.code().value()!=ENOENT) throw; }
                t.attempts.back().result=t.done?"completed":"failed_killed";
                t.attempts.back().ended=now_ms();
            }
            j.completed+=t.done;
            if (!t.done && !terminal) enqueue_tile(j,i,policy_=="priority" && j.priority=="high"?state.high:state.normal);
        }
        state.next_id=std::max(state.next_id,j.id+1);
        Job& job=state.jobs.emplace(j.id,std::move(j)).first->second;
        if (!terminal) {
            job.source=decode_bmp(fs.read(path+"/input.bmp"));
            if (job.source.width!=job.width || job.source.height!=job.height)
                throw std::invalid_argument("job dimensions disagree with input.bmp");
            if (job.completed==int(job.tiles.size())) {
                // A previous final assembly may have committed before its metadata update.
                bool published=true;
                try { fs.stat(path+"/output.bmp"); }
                catch (const std::system_error& e) { if (e.code().value()!=ENOENT) throw; published=false; }
                if (published) {
                    job.status="completed"; job.finished=now_ms();
                    write_checkpoint(fs,job);
                    job.source={};
                } else {
                    assemble(fs,job);
                    state.finished.push_back(job.id);
                }
            } else write_checkpoint(fs,job);
        }
    }
}
void Scheduler::adopt_jobs(RecoveredJobs& state) noexcept {
    jobs_.swap(state.jobs);
    high_.swap(state.high);
    normal_.swap(state.normal);
    next_id_=state.next_id;
}
void Scheduler::restore() {
    RecoveredJobs state;
    recover_jobs(fs_,state);
    adopt_jobs(state);
    for (int id:state.finished) event("JOB_COMPLETE",{id,0,0},0,"Job completed");
}
Json Scheduler::submit(const User& user,const Json& req) {
    Job j;
    j.filename=req.at("filename").str();
    j.op=req.at("operation").str(); operation(j.op);
    j.priority=req.at("priority").str();
    if (j.priority!="high" && j.priority!="normal") throw std::invalid_argument("invalid priority");
    j.rows=req.at("tile_rows").integer(); j.cols=req.at("tile_cols").integer();
    j.delay=req.at("demo_delay_ms").integer();
    auto input=base64(req.at("image_base64").str());
    j.source=decode_bmp(input);
    j.width=j.source.width; j.height=j.source.height;
    if (j.rows<1 || j.cols<1 || j.rows>j.height || j.cols>j.width || j.delay<0 || j.delay>10000)
        throw std::invalid_argument("invalid grid or delay");
    std::lock_guard<std::mutex> lock(mutex_);
    auto fs=fs_.stats();
    int64_t count=int64_t(j.rows)*j.cols;
    if (count+5>fs.free_inodes) throw HttpError(507,"insufficient inodes");
    j.tiles.resize(count);
    auto needed=remaining(j);
    needed.data+=blocks(input.size())+blocks(1024+6*j.filename.size()+count*4)+1;
    needed.inodes+=5; // job directory, tiles directory, input, metadata, and next_job_id
    for (const auto& entry:jobs_) {
        const auto& other=entry.second;
        if (other.status!="queued" && other.status!="running") continue;
        auto pending=remaining(other);
        needed.data+=pending.data; needed.inodes+=pending.inodes;
    }
    if (needed.data>fs.free_blocks || needed.inodes>fs.free_inodes) throw HttpError(507,"insufficient simfs space");
    j.id=next_id_++; j.owner=user.name; j.created=now_ms();
    fs_.mkdir(j.path());
    try {
        fs_.mkdir(j.path()+"/tiles");
        fs_.write(j.path()+"/input.bmp",input);
        checkpoint(j);
        fs_.write("/next_job_id",std::to_string(next_id_));
    } catch (...) { erase_tree(fs_,j.path()); throw; }
    Job& job=jobs_.emplace(j.id,std::move(j)).first->second;
    event("JOB_SUBMIT",{job.id,0,0},0,"Job submitted");
    for (int i=0;i<count;++i) enqueue(job,i);
    wake_.notify_one();
    return Obj{{"job_id",job.id},{"status","queued"},{"total_tiles",count}};
}
Job& Scheduler::access(const User& u,int id) {
    auto it=jobs_.find(id);
    if (it==jobs_.end()) throw HttpError(404,"job not found");
    if (!u.admin() && it->second.owner!=u.name) throw HttpError(403,"forbidden");
    return it->second;
}
Json Scheduler::jobs(const User& u) {
    std::lock_guard<std::mutex> l(mutex_);
    Arr a;
    for (auto& [id,j]:jobs_) if (u.admin() || j.owner==u.name) a.push_back(j.summary());
    return Obj{{"jobs",std::move(a)}};
}
void Scheduler::erase_job(Job& j) {
    const int id=j.id;
    // Unpublish meta.json first so a crash mid-delete cannot resurrect a partial job on restart.
    try { fs_.remove(j.path()+"/meta.json"); }
    catch (const std::system_error& e) { if (e.code().value()!=ENOENT) throw; }
    erase_tree(fs_,j.path());
    event("JOB_DELETE",{id,0,0},0,"Job deleted");
    // Failed jobs may still have a terminated worker awaiting reap().
    for (auto& worker:workers_) if (worker.key.job==id) worker.key={};
    jobs_.erase(id);
}
Json Scheduler::delete_job(const User& u,int id,std::optional<int64_t> expected_created) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto& j=access(u,id);
    if (expected_created && j.created!=*expected_created)
        throw HttpError(409,"job identity mismatch");
    if (j.status!="completed" && j.status!="failed")
        throw HttpError(409,"cannot delete active job");
    erase_job(j);
    return Obj{{"deleted_job_id",id}};
}
Json Scheduler::cleanup(const User& u) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!u.admin()) throw HttpError(403,"forbidden");
    Arr ids;
    for (const auto& [id,j]:jobs_)
        if (j.status=="completed" || j.status=="failed") ids.emplace_back(id);
    for (const auto& id:ids) erase_job(jobs_.at(id.integer()));
    return Obj{{"deleted_count",ids.size()},{"deleted_job_ids",std::move(ids)}};
}
Json Scheduler::detail(const User& u,int id) {
    std::lock_guard<std::mutex> l(mutex_);
    auto& j=access(u,id);
    Arr a;
    for (int i=0;i<int(j.tiles.size());++i) a.push_back(j.detail(i));
    return Obj{{"job",j.summary()},{"tiles",std::move(a)}};
}
static void check_tile(const Job& j,int t) {
    if (t<0 || size_t(t)>=j.tiles.size()) throw HttpError(404,"tile not found");
}
Json Scheduler::history(const User& u,int id,int tile) {
    std::lock_guard<std::mutex> l(mutex_);
    auto& j=access(u,id); check_tile(j,tile);
    return j.history(tile);
}
Bytes Scheduler::image(const User& u,int id,int tile) {
    std::lock_guard<std::mutex> l(mutex_);
    auto& j=access(u,id);
    if (tile==-1) {
        if (j.status!="completed") throw HttpError(409,"result not ready");
        return fs_.read(j.path()+"/output.bmp");
    }
    check_tile(j,tile);
    if (!j.tiles[tile].done) throw HttpError(409,"tile not ready");
    return fs_.read(j.tile_path(tile));
}
}
