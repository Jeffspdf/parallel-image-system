#pragma once
#include "scheduler.hpp"
#include <atomic>

namespace pis {
void serve(Scheduler&,int port,const std::atomic<bool>& stopping);
}
