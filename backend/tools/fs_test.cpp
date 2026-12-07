#include "../fs/simfs.hpp"
#include <cerrno>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <string_view>
#include <system_error>
#ifdef __linux__
#include <csignal>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {
using namespace pis;
namespace fs = std::filesystem;

void check(bool ok,const char* message) {
    if (!ok) throw std::runtime_error(message);
}
struct Fixture {
    fs::path dir;
    Fixture() {
        auto stamp=std::chrono::steady_clock::now().time_since_epoch().count();
        do { dir=fs::temp_directory_path()/("pis_fs_"+std::to_string(stamp++)); }
        while (!fs::create_directory(dir));
    }
    ~Fixture() { std::error_code ec; fs::remove_all(dir,ec); }
};
void check_same_image(const std::string& disk,const std::string& backup) {
    std::ifstream live(disk,std::ios::binary), saved(backup,std::ios::binary);
    std::array<char,65536> a,b;
    for (uint64_t offset=0;offset<uint64_t(total_blocks)*block_size;offset+=a.size()) {
        check(bool(live.read(a.data(),a.size())) && bool(saved.read(b.data(),b.size())),
              "short read comparing full images");
        check(a==b,"restored disk bytes differ from backup");
    }
}
void flip_byte(const std::string& backup,std::streamoff offset) {
    std::fstream file(backup,std::ios::in|std::ios::out|std::ios::binary);
    file.exceptions(std::ios::failbit|std::ios::badbit);
    file.seekg(offset);
    char byte;
    file.get(byte);
    file.seekp(offset);
    file.put(char(byte^1));
    file.close();
}
constexpr char pixel_probe[]="unique backup pixel payload";
std::streamoff pixel_offset(const std::string& backup) {
    std::ifstream file(backup,std::ios::binary);
    Block b;
    for (uint32_t i=0;file.read(b.data(),b.size());++i)
        if (std::string_view(b.data()+4,sizeof(pixel_probe)-1)==pixel_probe)
            return std::streamoff(i)*block_size+4;
    throw std::runtime_error("cannot locate the allocated probe data block");
}
void expect_invalid(SimFS& fs,const std::string& backup) {
    auto generation=fs.generation();
    bool prepared=false;
    try {
        fs.restore_from(backup,[&]{ prepared=true; });
        throw std::runtime_error("accepted a corrupt backup");
    } catch (const std::invalid_argument&) {}
    check(!prepared,"invalid backup reached the cutover callback");
    check(fs.generation()==generation && fs.read("/live")=="after backup","corruption changed live state");
}
#ifdef __linux__
void crash_at_cutover() {
    Fixture tmp;
    auto disk=(tmp.dir/"cutover.img").string();
    auto backup=disk+".bak", original=disk+".original";
    {
        SimFS fs(disk,0);
        fs.write("/version","snapshot");
        fs.backup(backup);
        fs.write("/version","live");
    }
    fs::copy_file(disk,original);
    for (bool before:{true,false}) {
        auto child=fork();
        check(child>=0,"fork failed");
        if (!child) {
            try {
                SimFS fs(disk,0);
                fs.restore_from(backup,[&]{ if (before) raise(SIGKILL); });
                raise(SIGKILL);
            } catch (...) { _exit(2); }
            _exit(3);
        }
        int status;
        pid_t waited;
        do { waited=waitpid(child,&status,0); } while (waited<0 && errno==EINTR);
        check(waited==child && WIFSIGNALED(status) && WTERMSIG(status)==SIGKILL,"cutover crash not injected");
        check_same_image(disk,before?original:backup);
        SimFS remount(disk,0);
        check(remount.read("/version")==(before?"live":"snapshot"),"cutover crash broke remount");
    }
}
#endif
void run() {
#ifdef __linux__
    crash_at_cutover();
#endif
    Fixture tmp;
    auto disk=(tmp.dir/"disk.img").string();
    Bytes original(10000,'\0');
    for (size_t i=0;i<original.size();++i) original[i]=char(i*31);
    uint32_t initial_blocks,initial_inodes;
    {
        SimFS fs(disk,32);
        initial_blocks=fs.stats().free_blocks;
        initial_inodes=fs.stats().free_inodes;
        fs.mkdir("/a"); fs.mkdir("/a/b");
        fs.write("/a/b/file",original);
        check(fs.stat("/a/b").directory && !fs.stat("/a/b/file").directory &&
              fs.stat("/a/b/file").size==10000,"nested stat");
        check(fs.readdir("/")==std::vector<std::string>{"a"} &&
              fs.readdir("/a")==std::vector<std::string>{"b"} &&
              fs.readdir("/a/b")==std::vector<std::string>{"file"},"nested traversal");
        check(fs.read("/a/b/file")==original && fs.stats().free_blocks==initial_blocks-3,"chained write");
        fs.write("/a/b/file","short");
        check(fs.read("/a/b/file")=="short" && fs.stats().free_blocks==initial_blocks-1,"overwrite reclamation");

        std::promise<void> start;
        auto gate=start.get_future().share();
        auto writer=[&](char c) {
            gate.wait();
            for (int i=0;i<8;++i) fs.write("/a/b/file",Bytes(10000,c));
        };
        auto first=std::async(std::launch::async,writer,'A');
        auto second=std::async(std::launch::async,writer,'B');
        start.set_value();
        first.get(); second.get();
        auto final=fs.read("/a/b/file");
        check((final==Bytes(10000,'A') || final==Bytes(10000,'B')) &&
              fs.stats().free_blocks==initial_blocks-3,"concurrent write tore data or leaked blocks");
        fs.write("/a/b/file",original);
    }
    {
        SimFS fs(disk,32);
        check(fs.read("/a/b/file")==original,"remount persistence");
        fs.write("/a/b/probe",pixel_probe);
        auto path=fs.default_backup_path();
        check(path==disk+".bak" && !fs.inspect_backup(path),"default backup path");
        auto before=fs.generation();
        check(fs.backup(path)==before && fs.inspect_backup(path)==before &&
              fs::file_size(path)==uint64_t(total_blocks)*block_size,"backup publication");
        fs.write("/a/b/file",Bytes(10000,'X'));
        fs.remove("/a/b/probe"); fs.remove("/a/b/file"); fs.remove("/a/b"); fs.remove("/a");
        fs.write("/live","after backup");
        const auto live_generation=fs.generation();
        struct Cancel {};
        try {
            fs.restore_from(path,[]{ throw Cancel{}; });
            throw std::runtime_error("injected restore exception ignored");
        } catch (Cancel&) {}
        check(fs.generation()==live_generation && fs.read("/live")=="after backup","failed cutover changed disk");
        check(fs.restore_from(path)==before && fs.generation()==before &&
              fs.readdir("/")==std::vector<std::string>{"a"} && fs.read("/a/b/file")==original,
              "backup round trip");
    }
    check_same_image(disk,disk+".bak");
    {
        SimFS fs(disk,32);
        auto path=fs.default_backup_path();
        fs.write("/live","after backup");
        for (auto offset:{std::streamoff(2*block_size),pixel_offset(path)}) {
            flip_byte(path,offset);
            expect_invalid(fs,path);
            flip_byte(path,offset);
        }
        check(fs.read("/a/b/file")==original,"corrupt backup damaged original file");
        // Both images have a valid full-disk seal, so only job preflight can reject them.
        fs.mkdir("/jobs"); fs.mkdir("/jobs/1");
        for (const char* invalid:{"{","{\"job\":{},\"history\":[]}"}) {
            fs.write("/jobs/1/meta.json",invalid);
            auto bad=(tmp.dir/(std::string(invalid)=="{"?"syntax.bak":"schema.bak")).string();
            fs.backup(bad);
            expect_invalid(fs,bad);
        }
        fs.remove("/jobs/1/meta.json"); fs.remove("/jobs/1"); fs.remove("/jobs");
        fs.remove("/a/b/probe");
        fs.remove("/live"); fs.remove("/a/b/file"); fs.remove("/a/b"); fs.remove("/a");
        check(fs.stats().free_blocks==initial_blocks && fs.stats().free_inodes==initial_inodes,
              "delete leaked blocks or inodes");
        fs.write("/keep",original);
        fs.write("/fill",Bytes(size_t(fs.stats().free_blocks)*(block_size-4),'F'));
        check(fs.stats().free_blocks==0,"disk did not fill");
        try {
            fs.write("/keep","replacement");
            throw std::runtime_error("full disk accepted a write");
        } catch (const std::system_error& e) {
            if (e.code().value()!=ENOSPC) throw;
        }
        check(fs.read("/keep")==original,"ENOSPC damaged existing bytes");
        fs.remove("/fill");
        fs.write("/keep","recovered");
        check(fs.read("/keep")=="recovered" && fs.stats().free_blocks==initial_blocks-1,"reuse after ENOSPC");
    }
}
}
int main() {
    try { run(); std::cout<<"ALL FS TESTS PASSED!\n"; }
    catch (const std::exception& e) { std::cerr<<"fs_test: "<<e.what()<<'\n'; return 1; }
}
