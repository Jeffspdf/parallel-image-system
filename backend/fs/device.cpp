#include "device.hpp"
#include "../bytes.hpp"
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <stdexcept>
#include <system_error>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace pis {
static void fail(const char* what) { throw std::system_error(errno,std::generic_category(),what); }
Device::Device(const std::string& path, size_t cap) : path_(path), capacity_(cap) {
    fd_ = open(path.c_str(),O_RDWR|O_CREAT|O_CLOEXEC,0600);
    if (fd_<0) fail("open disk");
    try {
        if (flock(fd_,LOCK_EX|LOCK_NB)<0) fail("lock disk");
        struct stat st{};
        if (fstat(fd_,&st)<0) fail("stat disk");
        if (!S_ISREG(st.st_mode)) throw std::runtime_error("disk must be a regular file");
        fresh = st.st_size==0;
        const off_t size = off_t(block_size)*total_blocks;
        if (fresh && ftruncate(fd_,size)<0) fail("size disk");
        if (!fresh && st.st_size!=size) throw std::runtime_error("unexpected disk size");
    } catch (...) { close(fd_); throw; }
}
Device::~Device() {
    if (temporary_) unlink(path_.c_str());
    close(fd_);
}
static Block read_block(int fd,uint32_t id) {
    if (id>=total_blocks) throw std::out_of_range("invalid disk block");
    Block b;
    for (size_t pos=0;pos<b.size();) {
        ssize_t n=pread(fd,b.data()+pos,b.size()-pos,off_t(id)*block_size+pos);
        if (n<0 && errno==EINTR) continue;
        if (n<0) fail("pread");
        if (!n) throw std::runtime_error("short disk read");
        pos+=n;
    }
    return b;
}
Block Device::read(uint32_t id) {
    auto it=index_.find(id);
    if (it!=index_.end()) {
        ++hits_;
        lru_.splice(lru_.begin(),lru_,it->second);
        return it->second->second;
    }
    ++misses_;
    auto b=read_block(fd_,id);
    if (capacity_) {
        if (lru_.size()==capacity_) { index_.erase(lru_.back().first); lru_.pop_back(); }
        lru_.emplace_front(id,b);
        index_[id]=lru_.begin();
    }
    return b;
}
static void write_block(int fd,uint32_t id,const Block& b) {
    if (id>=total_blocks) throw std::runtime_error("invalid disk block");
    for (size_t pos=0;pos<b.size();) {
        ssize_t n=pwrite(fd,b.data()+pos,b.size()-pos,off_t(id)*block_size+pos);
        if (n<0 && errno==EINTR) continue;
        if (n<0) fail("pwrite");
        if (!n) throw std::runtime_error("short disk write");
        pos+=n;
    }
}
void Device::write(uint32_t id,const Block& b) {
    write_block(fd_,id,b);
    auto it=index_.find(id);
    if (it!=index_.end()) { it->second->second=b; lru_.splice(lru_.begin(),lru_,it->second); }
}
void Device::sync() {
    while (fdatasync(fd_)<0) if (errno!=EINTR) fail("fdatasync");
}
BackupImage::BackupImage(const std::string& path) {
    fd_=open(path.c_str(),O_RDONLY|O_CLOEXEC|O_NONBLOCK);
    if (fd_<0) fail("open backup");
    try {
        struct stat st{};
        if (fstat(fd_,&st)<0) fail("stat backup");
        if (!S_ISREG(st.st_mode) || st.st_size!=off_t(total_blocks)*block_size)
            throw std::invalid_argument("invalid backup image size or type");
    } catch (...) { close(fd_); throw; }
}
BackupImage::~BackupImage() { close(fd_); }
Block BackupImage::read(uint32_t id) const { return read_block(fd_,id); }
void Device::clear_cache() {
    index_.clear();
    lru_.clear();
}
namespace {
// Only bytes 72..79 (the checksum itself) are zeroed for CRC-64/ECMA.
// The marker and all other bytes, including unused blocks, are covered.
constexpr size_t marker_offset=64, crc_offset=72;
constexpr char marker[]="PISCRC01";
uint64_t update_crc(uint64_t crc,const Block& page) {
    static const auto table=[] {
        std::array<uint64_t,256> values{};
        for (unsigned i=0;i<values.size();++i) {
            uint64_t v=uint64_t(i)<<56;
            for (int bit=0;bit<8;++bit)
                v=(v<<1)^((v>>63)?UINT64_C(0x42f0e1eba9ea3693):0);
            values[i]=v;
        }
        return values;
    }();
    for (unsigned char byte:page) crc=(crc<<8)^table[(crc>>56)^byte];
    return crc;
}
// After rename report any durability error without throwing past the cutover.
int publish(const std::string& tmp,const std::string& dst) {
    auto slash=dst.rfind('/');
    auto parent=slash==dst.npos?".":slash==0?"/":dst.substr(0,slash);
    if (rename(tmp.c_str(),dst.c_str())<0) fail("rename image");
    int dir;
    do { dir=open(parent.c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC); } while (dir<0 && errno==EINTR);
    if (dir<0) return errno;
    int rc;
    do { rc=fsync(dir); } while (rc<0 && errno==EINTR);
    int err=rc<0?errno:0;
    if (close(dir)<0 && !err) err=errno;
    return err;
}
}
void BackupImage::verify_checksum(int copy_fd) const {
    Block header=read(0);
    if (std::memcmp(header.data()+marker_offset,marker,8))
        throw std::invalid_argument("backup has no whole-image checksum");
    if (copy_fd>=0) write_block(copy_fd,0,header);
    uint64_t expected=u32(header.data()+crc_offset) | (uint64_t(u32(header.data()+crc_offset+4))<<32);
    std::memset(header.data()+crc_offset,0,8);
    uint64_t crc=update_crc(0,header);
    for (uint32_t id=1;id<total_blocks;++id) {
        auto page=read(id);
        crc=update_crc(crc,page);
        if (copy_fd>=0) write_block(copy_fd,id,page);
    }
    if (crc!=expected) throw std::invalid_argument("backup whole-image checksum mismatch");
}
void Device::copy_to_file(const std::string& dst_path) {
    sync();
    struct stat src{};
    if (fstat(fd_,&src)<0) fail("stat disk");
    const auto tmp=dst_path+".tmp";
    for (const auto* name:{&dst_path,&tmp}) {
        struct stat dst{};
        if (stat(name->c_str(),&dst)==0 && src.st_dev==dst.st_dev && src.st_ino==dst.st_ino)
            throw std::invalid_argument("backup path refers to the mounted disk");
    }
    // A crash can leave an unpublished temporary file.
    if (unlink(tmp.c_str())<0 && errno!=ENOENT) fail("remove old temporary backup");
    int out=open(tmp.c_str(),O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC,0600);
    if (out<0) fail("create backup");
    try {
        Block header=read_block(fd_,0);
        std::memcpy(header.data()+marker_offset,marker,8);
        std::memset(header.data()+crc_offset,0,8);
        uint64_t crc=update_crc(0,header);
        for (uint32_t id=1;id<total_blocks;++id) {
            auto page=read_block(fd_,id);
            crc=update_crc(crc,page);
            write_block(out,id,page);
        }
        put32(header.data()+crc_offset,uint32_t(crc));
        put32(header.data()+crc_offset+4,uint32_t(crc>>32));
        write_block(out,0,header);
        while (fsync(out)<0) if (errno!=EINTR) fail("fsync backup");
        int rc=close(out); out=-1;
        if (rc<0) fail("close backup");
        int err=publish(tmp,dst_path);
        if (err) throw std::system_error(err,std::generic_category(),"sync backup directory");
    } catch (...) {
        if (out>=0) close(out);
        unlink(tmp.c_str());
        throw;
    }
}
void Device::replace_from_file(const std::string& path) {
    replace_from_file(BackupImage(path));
}
void Device::replace_from_file(const BackupImage& image) {
    Device staged(*this,image);
    int err=install(staged);
    if (err) throw std::system_error(err,std::generic_category(),"sync restored disk directory");
}
Device::Device(const Device& live,const BackupImage& backup)
    :path_(live.path_+".restore.XXXXXX"),temporary_(true),capacity_(live.capacity_),fresh(false) {
    fd_=mkostemp(path_.data(),O_CLOEXEC);
    if (fd_<0) fail("create restore staging file");
    try {
        if (flock(fd_,LOCK_EX|LOCK_NB)<0) fail("lock staged disk");
        backup.verify_checksum(fd_);
        sync();
    } catch (...) { unlink(path_.c_str()); close(fd_); throw; }
}
int Device::install(Device& staged) {
    staged.sync();
    int err=publish(staged.path_,path_);
    staged.temporary_=false;
    std::swap(fd_,staged.fd_);
    clear_cache();
    return err;
}
}
