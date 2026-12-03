#include "device.hpp"
#include <cerrno>
#include <fcntl.h>
#include <stdexcept>
#include <system_error>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace pis {
static void fail(const char* what) { throw std::system_error(errno,std::generic_category(),what); }
Device::Device(const std::string& path, size_t cap) : capacity_(cap) {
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
Device::~Device() { close(fd_); }
Block Device::read(uint32_t id) {
    if (id>=total_blocks) throw std::runtime_error("invalid disk block");
    auto it=index_.find(id);
    if (it!=index_.end()) {
        ++hits_;
        lru_.splice(lru_.begin(),lru_,it->second);
        return it->second->second;
    }
    ++misses_;
    Block b;
    for (size_t pos=0;pos<b.size();) {
        ssize_t n=pread(fd_,b.data()+pos,b.size()-pos,off_t(id)*block_size+pos);
        if (n<0 && errno==EINTR) continue;
        if (n<0) fail("pread");
        if (!n) throw std::runtime_error("short disk read");
        pos+=n;
    }
    if (capacity_) {
        if (lru_.size()==capacity_) { index_.erase(lru_.back().first); lru_.pop_back(); }
        lru_.emplace_front(id,b);
        index_[id]=lru_.begin();
    }
    return b;
}
void Device::write(uint32_t id,const Block& b) {
    if (id>=total_blocks) throw std::runtime_error("invalid disk block");
    for (size_t pos=0;pos<b.size();) {
        ssize_t n=pwrite(fd_,b.data()+pos,b.size()-pos,off_t(id)*block_size+pos);
        if (n<0 && errno==EINTR) continue;
        if (n<0) fail("pwrite");
        if (!n) throw std::runtime_error("short disk write");
        pos+=n;
    }
    auto it=index_.find(id);
    if (it!=index_.end()) { it->second->second=b; lru_.splice(lru_.begin(),lru_,it->second); }
}
void Device::sync() {
    while (fdatasync(fd_)<0) if (errno!=EINTR) fail("fdatasync");
}
}
