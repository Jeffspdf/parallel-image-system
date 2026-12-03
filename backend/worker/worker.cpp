#include "worker.hpp"
#include <cerrno>
#include <chrono>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

namespace pis {
Bytes task_frame(AttemptKey k,const Image& src,Rect tile,Operation op,int delay) {
    auto r=neighborhood(tile,src.width,src.height,op);
    Image patch=crop(src,r);
    Bytes frame;
    frame.reserve(48+patch.bgr.size());
    append32(frame,44+patch.bgr.size());
    for (int v:{k.job,k.tile,k.attempt,int(op),delay,r.w,r.h,tile.x-r.x,tile.y-r.y,tile.w,tile.h})
        append32(frame,v);
    frame+=patch.bgr;
    return frame;
}
static bool transfer(char* p,size_t size,bool sending) {
    while (size) {
        ssize_t n=sending ? send(STDIN_FILENO,p,size,MSG_NOSIGNAL) : read(STDIN_FILENO,p,size);
        if (n<0 && errno==EINTR) continue;
        if (n<=0) return false;
        p+=n; size-=n;
    }
    return true;
}
int worker_main() {
    try {
        char header[4];
        while (transfer(header,4,false)) {
            size_t n=u32(header);
            if (n<44 || n>max_frame) return 2;
            Bytes msg(n,0);
            if (!transfer(msg.data(),n,false)) return 2;
            auto field=[&](int i){return int(u32(msg.data()+4*i));};
            int op=field(3), delay=field(4);
            if (op<0 || op>2 || delay<0) return 2;
            Image patch{field(5),field(6),msg.substr(44)};
            Rect tile{field(7),field(8),field(9),field(10)};
            std::this_thread::sleep_for(std::chrono::milliseconds(delay));
            auto bmp=encode_bmp(process(patch,tile,Operation(op)));
            Bytes reply;
            append32(reply,12+bmp.size());
            reply.append(msg,0,12);
            reply+=bmp;
            if (!transfer(reply.data(),reply.size(),true)) return 2;
        }
        return 0;
    } catch (...) { return 2; }
}
}
