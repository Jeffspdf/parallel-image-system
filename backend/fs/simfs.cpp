#include "simfs.hpp"
#include "../server/checkpoint.hpp"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <system_error>
#include <sys/stat.h>

namespace pis {
namespace {
constexpr uint32_t inode_count=4096, inode_size=96, payload=block_size-4;
constexpr uint32_t bank_blocks=2+inode_count*inode_size/block_size;
constexpr uint32_t first_data=2+2*bank_blocks;
constexpr size_t bank_size=bank_blocks*block_size;
uint32_t record(int i) { return 2*block_size+i*inode_size; }
bool bit(const Bytes& m,size_t base,int i) { return (uint8_t(m[base+i/8])>>(i%8))&1; }
void mark(Bytes& m,size_t base,int i,bool set) {
    auto& b=m[base+i/8];
    unsigned mask=1u<<(i%8);
    b=static_cast<char>(set ? uint8_t(b)|mask : uint8_t(b)&~mask);
}
uint32_t checksum(const char* p,size_t n) {
    uint32_t h=2166136261u;
    for (size_t i=0;i<n;++i) h=(h^uint8_t(p[i]))*16777619u;
    return h;
}
[[noreturn]] void error(int code,const char* msg) {
    throw std::system_error(code,std::generic_category(),msg);
}
void valid_name(const std::string& s) {
    if (s.empty() || s.size()>79 || s=="." || s==".." || s.find('\0')!=s.npos)
        error(EINVAL,"invalid path component");
}
std::pair<std::string,std::string> split(const std::string& path) {
    auto i=path.rfind('/');
    if (i==path.npos || path.front()!='/') error(EINVAL,"absolute path required");
    auto name=path.substr(i+1);
    valid_name(name);
    return {i ? path.substr(0,i) : "/",name};
}
uint64_t header_generation(const Block& h) {
    if (std::memcmp(h.data(),"PISFS001",8) || u32(&h[8])!=block_size ||
        u32(&h[12])!=total_blocks || u32(&h[16])!=inode_count ||
        u32(&h[40])!=checksum(h.data(),40)) return 0;
    return u32(&h[28]) | (uint64_t(u32(&h[32]))<<32);
}
struct Metadata {
    std::array<Bytes,2> banks;
    int active=1;
    uint64_t generation=0;
    uint32_t free_blocks=0, free_inodes=0;
    bool blank=true;
};
template<class Disk> Metadata load_metadata(Disk& disk,bool strict) {
    Metadata state;
    int valid=0;
    for (int bank=0;bank<2;++bank) {
        Block h=disk.read(bank);
        if (h==Block{}) continue; // the first commit has only one published bank
        state.blank=false;
        uint64_t gen=header_generation(h);
        if (!gen) {
            if (strict) throw std::invalid_argument("invalid backup superblock");
            continue;
        }
        Bytes m;
        m.reserve(bank_size);
        for (uint32_t b=0;b<bank_blocks;++b) {
            auto page=disk.read(2+bank*bank_blocks+b);
            m.append(page.data(),block_size);
        }
        if (u32(&h[36])!=checksum(m.data(),m.size())) {
            if (strict) throw std::invalid_argument("backup metadata checksum mismatch");
            continue;
        }
        ++valid;
        state.banks[bank]=std::move(m);
        if (gen>state.generation) {
            state.active=bank; state.generation=gen;
            state.free_blocks=u32(&h[20]); state.free_inodes=u32(&h[24]);
        }
    }
    if (strict && (!valid || (valid==1 && state.generation!=1)))
        throw std::invalid_argument("backup missing a published superblock");
    return state;
}
}

SimFS::SimFS(const std::string& path,size_t cap) : disk_(path,cap) {
    auto state=disk_.fresh?Metadata{}:load_metadata(disk_,false);
    if (!state.blank) {
        if (!state.generation) throw std::runtime_error("no valid simfs superblock");
        banks_=std::move(state.banks);
        active_=state.active; generation_=state.generation;
        free_blocks_=state.free_blocks; free_inodes_=state.free_inodes;
        // After a torn commit, republish the surviving metadata into the bad
        // bank before exposing the mounted image to full-disk backups.
        if (banks_[1-active_].empty() && (generation_!=1 || disk_.read(1-active_)!=Block{}))
            commit(current(),free_blocks_,free_inodes_);
    } else {
        Bytes m(bank_size,0);
        for (uint32_t b=0;b<first_data;++b) mark(m,block_size,b,true);
        mark(m,0,0,true);
        put32(&m[record(0)],2);
        commit(std::move(m),total_blocks-first_data,inode_count-1);
    }
}
uint64_t SimFS::generation() {
    std::lock_guard<std::mutex> lock(mutex_);
    return generation_;
}
std::optional<uint64_t> SimFS::inspect_backup(const std::string& path) {
    auto info=inspect_backup_info(path);
    if (info.timestamp_ms && !info.generation) throw std::invalid_argument("invalid backup");
    return info.generation;
}
BackupInfo SimFS::inspect_backup_info(const std::string& path) {
    std::lock_guard<std::mutex> lock(mutex_);
    struct stat st{};
    if (::stat(path.c_str(),&st)<0) {
        if (errno!=ENOENT) error(errno,"stat backup");
        backup_key_.reset();
        return {};
    }
    BackupKey key{st.st_dev,st.st_ino,st.st_size,st.st_mtim.tv_sec,st.st_mtim.tv_nsec};
    if (backup_key_ && *backup_key_==key) return cached_backup_;
    BackupInfo info{int64_t(st.st_mtim.tv_sec)*1000+st.st_mtim.tv_nsec/1000000,std::nullopt};
    try {
        BackupImage image(path);
        image.verify_checksum();
        info.generation=load_metadata(image,true).generation;
    } catch (const std::invalid_argument&) {
        // The file exists, but its size, checksum or metadata is invalid.
    } catch (const std::system_error& e) {
        if (e.code().value()!=ENOENT) throw;
        backup_key_.reset();
        return {};
    }
    cached_backup_=info;
    backup_key_=key;
    return info;
}
uint64_t SimFS::backup(const std::string& path) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!writable_) error(EIO,"disk needs remount");
    backup_key_.reset();
    disk_.copy_to_file(path);
    return generation_;
}
uint64_t SimFS::restore_from(const std::string& path) {
    return restore_from(path,{});
}
uint64_t SimFS::restore_from(const std::string& path,const std::function<void()>& before_replace) {
    return restore_staged(path,[&](SimFS&) { if (before_replace) before_replace(); },{});
}
SimFS::SimFS(const Device& live,const BackupImage& backup):disk_(live,backup) {
    auto state=load_metadata(disk_,true);
    banks_=std::move(state.banks);
    active_=state.active; generation_=state.generation;
    free_blocks_=state.free_blocks; free_inodes_=state.free_inodes;
}
uint64_t SimFS::restore_staged(const std::string& path,const std::function<void(SimFS&)>& prepare,
                               const std::function<void()>& installed) {
    std::lock_guard<std::mutex> lock(mutex_);
    BackupImage image(path);
    SimFS staged(disk_,image);
    uint64_t snapshot_generation=staged.generation_;
    validate_backup_jobs(staged);
    if (prepare) prepare(staged);
    int err=disk_.install(staged.disk_);
    banks_.swap(staged.banks_);
    active_=staged.active_; generation_=staged.generation_;
    free_blocks_=staged.free_blocks_; free_inodes_=staged.free_inodes_;
    writable_=true;
    if (installed) installed();
    if (err) throw std::system_error(err,std::generic_category(),"sync restored disk directory");
    return snapshot_generation;
}
void SimFS::commit(Bytes next,uint32_t blocks,uint32_t inodes) {
    if (!writable_) error(EIO,"disk needs remount");
    int bank=1-active_;
    auto& old=banks_[bank];
    // The active bank and its data are untouched until the new header is durable.
    try {
        for (uint32_t b=0;b<bank_blocks;++b) {
            const char* p=next.data()+b*block_size;
            if (old.size()==bank_size && !std::memcmp(p,old.data()+b*block_size,block_size)) continue;
            Block page;
            std::memcpy(page.data(),p,block_size);
            disk_.write(2+bank*bank_blocks+b,page);
        }
        disk_.sync();
        Block h{};
        std::memcpy(h.data(),"PISFS001",8);
        put32(&h[8],block_size); put32(&h[12],total_blocks); put32(&h[16],inode_count);
        put32(&h[20],blocks); put32(&h[24],inodes);
        put32(&h[28],generation_+1); put32(&h[32],(generation_+1)>>32);
        put32(&h[36],checksum(next.data(),next.size())); put32(&h[40],checksum(h.data(),40));
        disk_.write(bank,h);
        disk_.sync();
    } catch (...) { writable_=false; throw; }
    old=std::move(next);
    ++generation_; active_=bank; free_blocks_=blocks; free_inodes_=inodes;
}
int SimFS::child(int parent,const std::string& name) const {
    const auto& m=current();
    if (u32(&m[record(parent)])!=2) error(ENOTDIR,"parent");
    for (unsigned i=1;i<inode_count;++i) {
        auto p=&m[record(i)];
        if (bit(m,0,i) && u32(p+4)==uint32_t(parent) && name==p+16) return i;
    }
    return -1;
}
int SimFS::resolve(const std::string& path) const {
    if (path.empty() || path.front()!='/') error(EINVAL,"absolute path required");
    int id=0;
    for (size_t start=1; start<path.size();) {
        auto end=path.find('/',start);
        auto name=path.substr(start,end-start);
        valid_name(name);
        id=child(id,name);
        if (id<0) error(ENOENT,"path");
        if (end==path.npos) break;
        start=end+1;
    }
    if (path.back()=='/' && u32(&current()[record(id)])!=2) error(ENOTDIR,"path");
    return id;
}
std::vector<uint32_t> SimFS::chain(int id) {
    auto p=&current()[record(id)];
    uint32_t b=u32(p+12), n=(uint64_t(u32(p+8))+payload-1)/payload;
    std::vector<uint32_t> ids;
    for (uint32_t i=0;i<n;++i) {
        if (b<first_data || b>=total_blocks || !bit(current(),block_size,b))
            error(EIO,"invalid block chain");
        ids.push_back(b);
        auto block=disk_.read(b);
        b=u32(block.data());
    }
    if (b) error(EIO,"invalid chain end");
    return ids;
}
void SimFS::replace(const std::string& path,const Bytes& data,bool dir) {
    if (!writable_) error(EIO,"disk needs remount");
    auto [parent_path,name]=split(path);
    int parent=resolve(parent_path), id=child(parent,name);
    bool create=id<0;
    if (!create && dir) error(EEXIST,"mkdir");
    if (!create && u32(&current()[record(id)])==2) error(EISDIR,"write");
    if (data.size()>uint64_t(free_blocks_)*payload || (create && !free_inodes_))
        error(ENOSPC,"simfs");
    Bytes next=current();
    if (create) {
        for (id=1; id<int(inode_count) && bit(next,0,id); ++id) {}
        if (id==int(inode_count)) error(ENOSPC,"inode table");
        mark(next,0,id,true);
    }
    size_t count=(data.size()+payload-1)/payload;
    std::vector<uint32_t> allocated;
    for (uint32_t b=first_data;allocated.size()<count && b<total_blocks;++b)
        if (!bit(next,block_size,b)) { allocated.push_back(b); mark(next,block_size,b,true); }
    if (allocated.size()!=count) error(ENOSPC,"data blocks");
    for (size_t i=0;i<count;++i) {
        Block block{};
        put32(block.data(),i+1<count ? allocated[i+1] : 0);
        size_t start=i*payload;
        std::memcpy(block.data()+4,data.data()+start,std::min<size_t>(payload,data.size()-start));
        disk_.write(allocated[i],block);
    }
    std::vector<uint32_t> freed;
    if (!create) freed=chain(id);
    for (auto b:freed) mark(next,block_size,b,false);
    char* p=&next[record(id)];
    std::memset(p,0,inode_size);
    put32(p,dir ? 2 : 1); put32(p+4,parent); put32(p+8,data.size());
    put32(p+12,count ? allocated[0] : 0);
    std::memcpy(p+16,name.data(),name.size());
    commit(std::move(next),free_blocks_-count+freed.size(),free_inodes_-create);
}
void SimFS::write(const std::string& path,const Bytes& data) {
    std::lock_guard<std::mutex> lock(mutex_);
    replace(path,data,false);
}
void SimFS::mkdir(const std::string& path) {
    std::lock_guard<std::mutex> lock(mutex_);
    replace(path,{},true);
}
Stat SimFS::stat(const std::string& path) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto p=&current()[record(resolve(path))];
    return {u32(p)==2,u32(p+8)};
}
std::vector<std::string> SimFS::readdir(const std::string& path) {
    std::lock_guard<std::mutex> lock(mutex_);
    unsigned parent=resolve(path);
    if (u32(&current()[record(parent)])!=2) error(ENOTDIR,"readdir");
    std::vector<std::string> names;
    for (unsigned i=1;i<inode_count;++i) {
        auto p=&current()[record(i)];
        if (bit(current(),0,i) && u32(p+4)==parent) names.emplace_back(p+16);
    }
    return names;
}
Bytes SimFS::read(const std::string& path) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto p=&current()[record(resolve(path))];
    if (u32(p)==2) error(EISDIR,"read");
    uint32_t b=u32(p+12), left=u32(p+8);
    Bytes out;
    out.reserve(left);
    while (left) {
        if (b<first_data || b>=total_blocks || !bit(current(),block_size,b)) error(EIO,"file chain");
        auto page=disk_.read(b);
        uint32_t n=std::min(payload,left);
        out.append(page.data()+4,n);
        left-=n; b=u32(page.data());
    }
    if (b) error(EIO,"file chain end");
    return out;
}
void SimFS::remove(const std::string& path) {
    std::lock_guard<std::mutex> lock(mutex_);
    int id=resolve(path);
    if (!id) error(EBUSY,"root");
    Bytes next=current();
    if (u32(&next[record(id)])==2)
        for (unsigned i=1;i<inode_count;++i)
            if (bit(next,0,i) && u32(&next[record(i)+4])==uint32_t(id)) error(ENOTEMPTY,"directory");
    auto freed=chain(id);
    for (auto b:freed) mark(next,block_size,b,false);
    mark(next,0,id,false);
    commit(std::move(next),free_blocks_+freed.size(),free_inodes_+1);
}
FsStats SimFS::stats() {
    std::lock_guard<std::mutex> lock(mutex_);
    return {free_blocks_,free_inodes_,disk_.stats()};
}
}
