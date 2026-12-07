#pragma once
#include <string>

namespace pis {
struct Job;
class SimFS;
Job decode_checkpoint(const std::string& raw,const std::string& directory);
void validate_backup_jobs(SimFS& fs);
}
