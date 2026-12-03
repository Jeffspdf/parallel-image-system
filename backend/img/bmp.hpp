#pragma once
#include "../bytes.hpp"

namespace pis {
enum class Operation : uint32_t { grayscale, invert, blur };
Operation operation(const std::string& name);
struct Rect { int x, y, w, h; };
struct Image { int width, height; Bytes bgr; }; // top row first, without padding
Image decode_bmp(const Bytes& bmp);
Bytes encode_bmp(const Image& image);
Rect tile_rect(int width, int height, int rows, int cols, int id);
Rect neighborhood(Rect tile, int width, int height, Operation op);
Image crop(const Image& image, Rect r);
Image process(const Image& source, Rect region, Operation op);
void paste(Image& output, Rect r, const Image& tile);
}
