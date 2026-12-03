#include "bmp.hpp"
#include <algorithm>
#include <cstring>
#include <limits>
#include <stdexcept>

namespace pis {
static size_t stride(int w) { return (size_t(w)*3 + 3) & ~size_t(3); }
Operation operation(const std::string& name) {
    if (name == "grayscale") return Operation::grayscale;
    if (name == "invert") return Operation::invert;
    if (name == "blur") return Operation::blur;
    throw std::invalid_argument("unknown operation");
}
Image decode_bmp(const Bytes& bmp) {
    auto bad = [] { throw std::invalid_argument("invalid 24-bit BMP"); };
    if (bmp.size() < 54 || bmp.compare(0,2,"BM") != 0) bad();
    const char* p = bmp.data();
    uint32_t dib = u32(p+14), offset = u32(p+10), w = u32(p+18), signed_h = u32(p+22);
    if (dib < 40 || uint64_t(dib)+14 > offset || offset > bmp.size() ||
        !w || w > INT32_MAX || !signed_h || signed_h == 0x80000000u ||
        u32(p+26) != (24u<<16 | 1) || u32(p+30) != 0) bad();
    bool top_down = signed_h > INT32_MAX;
    int h = static_cast<int>(top_down ? 0u-signed_h : signed_h);
    const size_t row = stride(w);
    if (size_t(h) > (bmp.size()-offset)/row) bad();
    Image image{int(w), h, Bytes(size_t(w)*3*h, 0)};
    for (int y=0; y<h; ++y)
        std::memcpy(&image.bgr[size_t(y)*w*3], p+offset+row*(top_down ? y : h-1-y), size_t(w)*3);
    return image;
}
Bytes encode_bmp(const Image& image) {
    const int w = image.width, h = image.height;
    if (w <= 0 || h <= 0 || image.bgr.size() != uint64_t(w)*h*3 ||
        uint64_t(stride(w))*h+54 > UINT32_MAX) throw std::invalid_argument("invalid image dimensions");
    Bytes bmp(54+stride(w)*h, 0);
    bmp.replace(0,2,"BM");
    put32(&bmp[2], bmp.size());
    put32(&bmp[10],54);
    put32(&bmp[14],40);
    put32(&bmp[18],w);
    put32(&bmp[22],h);
    put32(&bmp[26],24u<<16 | 1);
    put32(&bmp[34],bmp.size()-54);
    for (int y=0; y<h; ++y)
        std::memcpy(&bmp[54+stride(w)*(h-1-y)], image.bgr.data()+size_t(y)*w*3, size_t(w)*3);
    return bmp;
}
Rect tile_rect(int w, int h, int rows, int cols, int id) {
    const int row = id/cols, col = id%cols;
    int x = int(int64_t(col)*w/cols), y = int(int64_t(row)*h/rows);
    return {x,y,int(int64_t(col+1)*w/cols)-x,int(int64_t(row+1)*h/rows)-y};
}
Rect neighborhood(Rect r, int w, int h, Operation op) {
    if (op != Operation::blur) return r;
    int x = std::max(0,r.x-1), y = std::max(0,r.y-1);
    return {x,y,r.x+r.w+(r.x+r.w<w)-x,r.y+r.h+(r.y+r.h<h)-y};
}
static void validate(const Image& image, Rect r) {
    if (r.x<0 || r.y<0 || r.w<=0 || r.h<=0 || int64_t(r.x)+r.w>image.width ||
        int64_t(r.y)+r.h>image.height || image.bgr.size()!=uint64_t(image.width)*image.height*3)
        throw std::invalid_argument("invalid pixel region");
}
Image crop(const Image& image, Rect r) {
    validate(image,r);
    Image tile{r.w,r.h,Bytes(size_t(r.w)*r.h*3,0)};
    for (int j=0; j<r.h; ++j)
        std::memcpy(&tile.bgr[size_t(j)*r.w*3], image.bgr.data()+(size_t(r.y+j)*image.width+r.x)*3,size_t(r.w)*3);
    return tile;
}
Image process(const Image& source, Rect r, Operation op) {
    Image result = crop(source,r);
    for (int y=0; y<r.h; ++y) for (int x=0; x<r.w; ++x) {
        auto* p = reinterpret_cast<unsigned char*>(&result.bgr[(size_t(y)*r.w+x)*3]);
        if (op == Operation::invert) { for (int c=0;c<3;++c) p[c]=255-p[c]; }
        else if (op == Operation::grayscale) {
            p[0]=p[1]=p[2]=(114*p[0]+587*p[1]+299*p[2])/1000;
        } else {
            int sum[3]{}, n=0;
            for (int j=std::max(0,r.y+y-1); j<=std::min(source.height-1,r.y+y+1); ++j)
                for (int i=std::max(0,r.x+x-1); i<=std::min(source.width-1,r.x+x+1); ++i) {
                    auto q = reinterpret_cast<const unsigned char*>(source.bgr.data()+(size_t(j)*source.width+i)*3);
                    for (int c=0;c<3;++c) sum[c]+=q[c];
                    ++n;
                }
            for (int c=0;c<3;++c) p[c]=sum[c]/n;
        }
    }
    return result;
}
void paste(Image& output, Rect r, const Image& tile) {
    validate(output,r);
    if (tile.width!=r.w || tile.height!=r.h || tile.bgr.size()!=size_t(r.w)*r.h*3)
        throw std::invalid_argument("tile dimensions mismatch");
    for (int j=0;j<r.h;++j)
        std::memcpy(&output.bgr[(size_t(r.y+j)*output.width+r.x)*3],tile.bgr.data()+size_t(j)*r.w*3,size_t(r.w)*3);
}
}
