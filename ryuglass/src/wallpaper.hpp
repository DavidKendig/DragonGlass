// Photo wallpapers for the desktop and lock screen: JPEG/PNG loading scaled to cover
// the screen, and the list of pictures a slideshow cycles through.
#pragma once
#include <pixman.h>

#include <string>
#include <vector>

namespace ryu {

// Loads a JPEG or PNG and returns an opaque w x h image that covers the screen (scaled,
// centre-cropped). JPEGs are decoded at the smallest DCT scale that still covers the
// screen, so a 4K photo on a 1280x800 display only ever needs a 1920x1080 buffer.
pixman_image_t* loadWallpaper(const std::string& path, int w, int h);

// *.jpg, *.jpeg and *.png in `dir`, sorted by name.
std::vector<std::string> listWallpapers(const std::string& dir);

}  // namespace ryu
