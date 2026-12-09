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

// Pin the read-only inode so restore copies the same image it validated.
class BackupImage {
    int fd_;
public:
    void verify_checksum(int copy_fd=-1) const;
    explicit BackupImage(const std::string& path);
    ~BackupImage();
    BackupImage(const BackupImage&) = delete;
    BackupImage& operator=(const BackupImage&) = delete;
    Block read(uint32_t id) const;
};

// Serialized by the owning filesystem. Writes go straight to disk.
class Device {
    int fd_;
    std::string path_;
    bool temporary_=false;
    size_t capacity_;
    std::list<std::pair<uint32_t,Block>> lru_;
    std::unordered_map<uint32_t,decltype(lru_)::iterator> index_;
    uint64_t hits_ = 0, misses_ = 0;
public:
    bool fresh;
    Device(const std::string& path, size_t capacity);
    // A private, locked sibling containing exactly the verified backup bytes.
    Device(const Device& live,const BackupImage& backup);
    ~Device();
    Device(const Device&) = delete;
    Device& operator=(const Device&) = delete;
    Block read(uint32_t id);
    void write(uint32_t id, const Block& block);
    void sync();
    const std::string& path() const { return path_; }
    void clear_cache();
    void copy_to_file(const std::string& dst_path);
    void replace_from_file(const std::string& src_path);
    void replace_from_file(const BackupImage& image);
    // After rename, the new disk is installed even if directory fsync fails.
    // Return that errno so the caller can publish matching in-memory state first.
    int install(Device& staged);
    CacheStats stats() const { return {capacity_,hits_,misses_}; }
};
}
