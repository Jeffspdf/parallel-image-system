#include <algorithm>
#include <array>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using Pixel = std::array<unsigned char, 3>; // B, G, R
struct Image {
    std::size_t width, height;
    std::vector<Pixel> pixels; // top row first, without padding
    const Pixel& at(std::size_t x, std::size_t y) const { return pixels[y * width + x]; }
};

uint32_t little(const unsigned char* p, int bytes) {
    uint32_t n = 0;
    for (int i = 0; i < bytes; ++i) n |= uint32_t(p[i]) << (8 * i);
    return n;
}

Image read_bmp(const std::string& path) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) throw std::runtime_error(path + ": cannot open file");
    const std::streamoff length = in.tellg();
    unsigned char header[54];
    in.seekg(0);
    if (!in.read(reinterpret_cast<char*>(header), sizeof header) ||
        header[0] != 'B' || header[1] != 'M')
        throw std::runtime_error(path + ": invalid BMP header");
    const uint64_t offset = little(header + 10, 4), dib = little(header + 14, 4);
    const uint32_t width = little(header + 18, 4), raw_height = little(header + 22, 4);
    if (dib < 40 || offset < 14 + dib || !width || width > INT32_MAX || !raw_height ||
        little(header + 26, 2) != 1 || little(header + 28, 2) != 24 || little(header + 30, 4))
        throw std::runtime_error(path + ": expected a 24-bit uncompressed BMP");
    const bool top_down = raw_height > INT32_MAX;
    const uint32_t height = top_down ? 0u - raw_height : raw_height;
    const uint64_t row_bytes = uint64_t(width) * 3;
    const uint64_t stride = (row_bytes + 3) & ~uint64_t(3);
    if (length < 0 || offset + stride * height > uint64_t(length))
        throw std::runtime_error(path + ": incomplete pixel data");
    Image image{width, height, {}};
    const uint64_t count = uint64_t(width) * height;
    if (count > image.pixels.max_size()) throw std::runtime_error(path + ": image too large");
    image.pixels.resize(count);
    static_assert(sizeof(Pixel) == 3);
    in.seekg(offset);
    for (std::size_t row = 0; row < height; ++row) {
        const auto y = top_down ? row : height - 1 - row;
        if (!in.read(reinterpret_cast<char*>(&image.pixels[y * width]), row_bytes))
            throw std::runtime_error(path + ": incomplete pixel data");
        in.ignore(stride - row_bytes);
    }
    return image;
}

Pixel reference(const Image& image, std::size_t x, std::size_t y, const std::string& op) {
    auto p = image.at(x, y);
    if (op == "invert") {
        for (auto& c : p) c = 255 - c;
    } else if (op == "grayscale") {
        p.fill((299 * p[2] + 587 * p[1] + 114 * p[0]) / 1000);
    } else {
        std::array<int, 3> sum{};
        int count = 0;
        for (auto j = y ? y - 1 : 0; j <= std::min(y + 1, image.height - 1); ++j) {
            for (auto i = x ? x - 1 : 0; i <= std::min(x + 1, image.width - 1); ++i) {
                const auto& neighbor = image.at(i, j);
                for (int c = 0; c < 3; ++c) sum[c] += neighbor[c];
                ++count;
            }
        }
        for (int c = 0; c < 3; ++c) p[c] = sum[c] / count;
    }
    return p;
}

std::string rgb(const Pixel& p) {
    return "(" + std::to_string(p[2]) + ", " + std::to_string(p[1]) + ", " + std::to_string(p[0]) + ")";
}
}

int main(int argc, char** argv) {
    const char* usage = "Usage: verify_serial <input.bmp> <output.bmp> --operation <grayscale|invert|blur>";
    try {
        std::string op;
        std::vector<std::string> paths;
        bool positional = false;
        for (int i = 1; i < argc; ++i) {
            std::string arg = argv[i];
            if (positional) paths.push_back(arg);
            else if (arg == "--") positional = true;
            else if (arg == "-h" || arg == "--help") { std::cout << usage << '\n'; return 0; }
            else if (arg == "--operation" && i + 1 < argc) op = argv[++i];
            else if (arg.rfind("--operation=", 0) == 0) op = arg.substr(12);
            else if (arg.size() > 1 && arg.front() == '-') throw std::runtime_error(usage);
            else paths.push_back(arg);
        }
        if (paths.size() != 2 || (op != "grayscale" && op != "invert" && op != "blur"))
            throw std::runtime_error(usage);
        const auto source = read_bmp(paths[0]), actual = read_bmp(paths[1]);
        if (source.width != actual.width || source.height != actual.height) {
            std::cout << "MISMATCH: expected " << source.width << 'x' << source.height
                      << ", got " << actual.width << 'x' << actual.height << '\n';
            return 1;
        }
        for (std::size_t y = 0; y < source.height; ++y) {
            for (std::size_t x = 0; x < source.width; ++x) {
                const auto expected = reference(source, x, y, op);
                if (expected != actual.at(x, y)) {
                    std::cout << "MISMATCH at (" << x << ", " << y << "): expected RGB "
                              << rgb(expected) << ", got " << rgb(actual.at(x, y)) << '\n';
                    return 1;
                }
            }
        }
        std::cout << "MATCH: " << source.pixels.size() << " pixels (" << source.width << 'x'
                  << source.height << ", " << op << ")\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 2;
    }
}
