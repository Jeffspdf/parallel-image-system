#pragma once
#include "device.hpp"
#include "../bytes.hpp"
#include <mutex>
#include <functional>
#include <optional>
#include <vector>
#include <tuple>

namespace pis {
struct Stat { bool directory; uint32_t size; };
struct FsStats { uint32_t free_blocks, free_inodes; CacheStats cache; };

struct BackupInfo {
    std::optional<int64_t> timestamp_ms;
    std::optional<uint64_t> generation;
};

class SimFS {
    using BackupKey=std::tuple<uint64_t,uint64_t,int64_t,int64_t,int64_t>; // device, inode, size, mtime sec/nsec
    std::optional<BackupKey> backup_key_;
    BackupInfo cached_backup_;
    Device disk_;
    std::mutex mutex_;
    int active_ = 1;
    uint64_t generation_ = 0;
    bool writable_ = true;
    std::array<Bytes,2> banks_;
    uint32_t free_blocks_=0, free_inodes_=0;
    const Bytes& current() const { return banks_[active_]; }
    void commit(Bytes next,uint32_t blocks,uint32_t inodes);
    int resolve(const std::string& path) const;
    int child(int parent,const std::string& name) const;
    void replace(const std::string& path,const Bytes& data,bool dir);
    std::vector<uint32_t> chain(int inode) ;
    SimFS(const Device& live,const BackupImage& backup);
    friend class Scheduler;
    uint64_t restore_staged(const std::string&,const std::function<void(SimFS&)>& prepare,
                            const std::function<void()>& installed);
public:
    SimFS(const std::string& path,size_t cache);
    Stat stat(const std::string& path);
    std::vector<std::string> readdir(const std::string& path);
    Bytes read(const std::string& path);
    void write(const std::string& path,const Bytes& data);
    void mkdir(const std::string& path);
    void remove(const std::string& path);
    FsStats stats();
    std::string default_backup_path() const { return disk_.path()+".bak"; }
    uint64_t generation();
    BackupInfo inspect_backup_info(const std::string& path);
    std::optional<uint64_t> inspect_backup(const std::string& path);
    uint64_t backup(const std::string& dst_path);
    uint64_t restore_from(const std::string& src_path);
    uint64_t restore_from(const std::string& src_path,const std::function<void()>& before_replace);
};
}
