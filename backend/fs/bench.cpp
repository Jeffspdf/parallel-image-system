#include "device.hpp"
#include <cstdlib>
#include <cstdio>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <unistd.h>
#include <vector>

int main() {
    char name[]="/tmp/pis-bench-XXXXXX";
    int fd=mkstemp(name);
    if (fd<0) { std::perror("mkstemp"); return 1; }
    close(fd);
    int rc=0;
    try {
        std::vector<unsigned> trace;
        for (unsigned i=0;i<8192;++i) trace.push_back(i%8 ? i%32 : 32+(i/8)%256);
        std::cout << "capacity    hits  misses   hit rate\n";
        for (size_t capacity : {0,8,32,64,256}) {
            pis::Device d(name,capacity);
            for (auto b:trace) d.read(b);
            auto s=d.stats();
            std::cout << std::setw(8)<<capacity<<std::setw(8)<<s.hits<<std::setw(8)<<s.misses
                      <<std::setw(10)<<std::fixed<<std::setprecision(2)<<100.0*s.hits/trace.size()<<"%\n";
        }
    } catch (const std::exception& e) { std::cerr<<e.what()<<'\n'; rc=1; }
    unlink(name);
    return rc;
}
