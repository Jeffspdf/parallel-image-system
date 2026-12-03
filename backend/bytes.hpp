#pragma once
#include <cstdint>
#include <string>

namespace pis {
using Bytes = std::string;
inline uint32_t u32(const char* p) {
    const auto* b = reinterpret_cast<const unsigned char*>(p);
    return uint32_t(b[0]) | uint32_t(b[1]) << 8 | uint32_t(b[2]) << 16 | uint32_t(b[3]) << 24;
}
inline void put32(char* p, uint32_t value) {
    for (int i = 0; i < 4; ++i) p[i] = static_cast<char>(value >> (8*i));
}
inline void append32(Bytes& s, uint32_t value) {
    char p[4];
    put32(p, value);
    s.append(p, 4);
}
}
