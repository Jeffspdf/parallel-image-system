#include "checkpoint.hpp"
#include "scheduler.hpp"
#include <algorithm>
#include <cerrno>
#include <limits>
#include <system_error>

namespace pis {
Job decode_checkpoint(const std::string& raw,const std::string& directory) {
    auto meta=Json::parse(raw);
    const auto& s=meta.at("job");
    Job j;
    j.id=s.at("job_id").integer(); j.owner=s.at("owner").str(); j.filename=s.at("filename").str();
    j.op=s.at("operation").str(); j.priority=s.at("priority").str(); j.status=s.at("status").str();
    j.width=s.at("width").integer(); j.height=s.at("height").integer();
    j.rows=s.at("tile_rows").integer(); j.cols=s.at("tile_cols").integer();
    j.delay=meta.at("demo_delay_ms").integer(); j.created=s.at("created_at_ms").number();
    j.finished=s.at("finished_at_ms").null()?0:s.at("finished_at_ms").number();
    int count=s.at("total_tiles").integer();
    int completed=s.at("completed_tiles").integer();
    const auto& history=meta.at("history").array();
    bool terminal=j.status=="completed" || j.status=="failed";
    if (j.id<=0 || j.id==std::numeric_limits<int>::max() || directory!=std::to_string(j.id) ||
        j.owner.empty() || (j.op!="invert" && j.op!="grayscale" && j.op!="blur") ||
        (j.priority!="normal" && j.priority!="high") ||
        (!terminal && j.status!="queued" && j.status!="running") ||
        terminal==s.at("finished_at_ms").null() || j.delay<0 || j.delay>10000 ||
        j.rows<1 || j.rows>j.height || j.cols<1 || j.cols>j.width ||
        count!=int64_t(j.rows)*j.cols || count>4096 || history.size()!=size_t(count) ||
        completed<0 || completed>count || (j.status=="completed" && completed!=count))
        throw std::invalid_argument("invalid job checkpoint fields in "+directory);
    j.tiles.resize(count);
    int seen=0;
    for (int i=0;i<count;++i) {
        const auto& attempts=history[i].array();
        for (const auto& item:attempts) {
            const auto& f=item.array();
            if (f.size()!=5) throw std::invalid_argument("invalid checkpoint attempt length");
            Attempt a{f[0].integer(),f[1].number(),f[2].number(),f[3].number(),f[4].str()};
            if (a.pid<=0 || (a.result!="failed_killed" && a.result!="running" && a.result!="completed") ||
                ((a.result=="running")!=(a.ended==0)) ||
                (&item!=&attempts.back() && a.result!="failed_killed"))
                throw std::invalid_argument("invalid checkpoint attempt");
            j.tiles[i].attempts.push_back(std::move(a));
        }
        auto& t=j.tiles[i];
        t.done=!t.attempts.empty() && t.attempts.back().result=="completed";
        seen+=t.done;
    }
    if (seen!=completed) throw std::invalid_argument("invalid checkpoint completion count");
    return j;
}
void validate_backup_jobs(SimFS& fs) {
    auto roots=fs.readdir("/");
    if (std::find(roots.begin(),roots.end(),"jobs")==roots.end()) return;
    try {
        for (const auto& name:fs.readdir("/jobs"))
            decode_checkpoint(fs.read("/jobs/"+name+"/meta.json"),name);
    } catch (const std::system_error& e) {
        if (e.code().value()!=ENOENT && e.code().value()!=ENOTDIR && e.code().value()!=EISDIR) throw;
        throw std::invalid_argument("invalid job directory in backup");
    }
}
}
