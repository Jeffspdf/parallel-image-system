#pragma once
#include <array>
#include <cstdint>
#include <list>
#include <string>
#include <unordered_map>

namespace pis {
constexpr uint32_t block_size = 4096, total_blocks = 16384;
using Block = std::array<char,block_size>;
struct CacheStats { size_t capacity; uint64_t hits, misses; };

// Serialized by the owning filesystem. Writes go straight to disk.
class Device {
    int fd_;
    size_t capacity_;
    std::list<std::pair<uint32_t,Block>> lru_;
    std::unordered_map<uint32_t,decltype(lru_)::iterator> index_;
    uint64_t hits_ = 0, misses_ = 0;
public:
    bool fresh;
    Device(const std::string& path, size_t capacity);
    ~Device();
    Device(const Device&) = delete;
    Device& operator=(const Device&) = delete;
    Block read(uint32_t id);
    void write(uint32_t id, const Block& block);
    void sync();
    CacheStats stats() const { return {capacity_,hits_,misses_}; }
};
}
