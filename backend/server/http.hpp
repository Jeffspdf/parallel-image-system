#pragma once
#include "scheduler.hpp"
#include <atomic>
#include <string>

namespace pis {
void serve(Scheduler&,int port,const std::atomic<bool>& stopping,const std::string& bind_addr="127.0.0.1");
}
