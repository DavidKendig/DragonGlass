#include "wallpaper.hpp"

#include <dirent.h>

#include <algorithm>
#include <cmath>
#include <csetjmp>
#include <cstdio>
#include <cstdlib>

#include <jpeglib.h>

#include "render.hpp"
#include "util.hpp"

namespace ryu {

namespace {

struct JpegError {
    jpeg_error_mgr mgr;
    jmp_buf jump;
};

void jpegFail(j_common_ptr c) { longjmp(reinterpret_cast<JpegError*>(c->err)->jump, 1); }
void jpegQuiet(j_common_ptr, int) {}

// Decodes straight into a pixman x8r8g8b8 buffer (libjpeg-turbo's BGRX output matches it
// on little-endian), using the largest DCT downscale that still covers minW x minH.
pixman_image_t* loadJpeg(const std::string& path, int minW, int minH) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return nullptr;
    jpeg_decompress_struct cinfo;
    JpegError err;
    cinfo.err = jpeg_std_error(&err.mgr);
    err.mgr.error_exit = jpegFail;
    err.mgr.emit_message = jpegQuiet;
    pixman_image_t* volatile out = nullptr;
    if (setjmp(err.jump)) {  // corrupt or unsupported (e.g. CMYK) file
        jpeg_destroy_decompress(&cinfo);
        fclose(f);
        if (out) pixman_image_unref(out);
        return nullptr;
    }
    jpeg_create_decompress(&cinfo);
    jpeg_stdio_src(&cinfo, f);
    jpeg_read_header(&cinfo, TRUE);
    cinfo.out_color_space = JCS_EXT_BGRX;
    cinfo.scale_num = 1;
    cinfo.scale_denom = 1;
    for (unsigned d : {8u, 4u, 2u}) {
        if ((int)(cinfo.image_width / d) >= minW && (int)(cinfo.image_height / d) >= minH) {
            cinfo.scale_denom = d;
            break;
        }
    }
    cinfo.dct_method = JDCT_ISLOW;
    jpeg_start_decompress(&cinfo);
    int w = (int)cinfo.output_width, h = (int)cinfo.output_height;
    out = createImage(w, h, false);
    auto* base = reinterpret_cast<uint8_t*>(pixman_image_get_data(out));
    int stride = pixman_image_get_stride(out);
    while (cinfo.output_scanline < cinfo.output_height) {
        JSAMPROW row = base + (size_t)cinfo.output_scanline * stride;
        jpeg_read_scanlines(&cinfo, &row, 1);
    }
    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    fclose(f);
    return out;
}

bool hasExt(const std::string& name, std::initializer_list<const char*> exts) {
    std::string n = toLower(name);
    for (const char* e : exts) {
        size_t l = strlen(e);
        if (n.size() > l && n.compare(n.size() - l, l, e) == 0) return true;
    }
    return false;
}

}  // namespace

pixman_image_t* loadWallpaper(const std::string& path, int w, int h) {
    if (path.empty() || w <= 0 || h <= 0) return nullptr;
    pixman_image_t* src = hasExt(path, {".jpg", ".jpeg"}) ? loadJpeg(path, w, h) : loadPng(path);
    if (!src) return nullptr;
    int sw = pixman_image_get_width(src), sh = pixman_image_get_height(src);
    double sc = std::max((double)w / sw, (double)h / sh);
    int tw = std::max(w, (int)std::ceil(sw * sc)), th = std::max(h, (int)std::ceil(sh * sc));
    pixman_image_t* scaled = scaleImage(src, tw, th);
    pixman_image_unref(src);
    pixman_image_t* out = createImage(w, h, false);
    pixman_image_composite32(PIXMAN_OP_SRC, scaled, nullptr, out, (tw - w) / 2, (th - h) / 2, 0, 0, 0, 0, w, h);
    pixman_image_unref(scaled);
    return out;
}

std::vector<std::string> listWallpapers(const std::string& dir) {
    std::vector<std::string> out;
    DIR* d = opendir(dir.c_str());
    if (!d) return out;
    while (dirent* e = readdir(d)) {
        std::string n = e->d_name;
        if (n[0] != '.' && hasExt(n, {".jpg", ".jpeg", ".png"})) out.push_back(dir + "/" + n);
    }
    closedir(d);
    std::sort(out.begin(), out.end());
    return out;
}

}  // namespace ryu
