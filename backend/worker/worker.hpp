#pragma once
#include "../img/bmp.hpp"

namespace pis {
// Wire lengths and fields are unsigned 32-bit little-endian. Frame length excludes itself.
constexpr size_t max_frame = 64*1024*1024+128;
struct AttemptKey { int job=0,tile=0,attempt=0; };
Bytes task_frame(AttemptKey k,const Image& source,Rect tile,Operation op,int delay);
int worker_main();
}
