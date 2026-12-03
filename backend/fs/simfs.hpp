#pragma once
#include "device.hpp"
#include "../bytes.hpp"
#include <mutex>
#include <vector>

namespace pis {
struct Stat { bool directory; uint32_t size; };
struct FsStats { uint32_t free_blocks, free_inodes; CacheStats cache; };

class SimFS {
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
public:
    SimFS(const std::string& path,size_t cache);
    Stat stat(const std::string& path);
    std::vector<std::string> readdir(const std::string& path);
    Bytes read(const std::string& path);
    void write(const std::string& path,const Bytes& data);
    void mkdir(const std::string& path);
    void remove(const std::string& path);
    FsStats stats();
};
}
