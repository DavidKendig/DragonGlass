#include "text.hpp"

#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_MULTIPLE_MASTERS_H

#include <unistd.h>

#include "util.hpp"

namespace ryu {

static bool exists(const std::string& p) { return access(p.c_str(), R_OK) == 0; }

static std::string firstExisting(std::initializer_list<const char*> paths) {
    for (const char* p : paths)
        if (exists(p)) return p;
    return {};
}

Font::Font(void* library, const std::string& path, int pixelSize, int weight) : size_(pixelSize) {
    FT_Face face = nullptr;
    if (path.empty() || FT_New_Face((FT_Library)library, path.c_str(), 0, &face) != 0) return;
    // Variable fonts: set the weight axis.
    if (FT_HAS_MULTIPLE_MASTERS(face)) {
        FT_MM_Var* mm = nullptr;
        if (FT_Get_MM_Var(face, &mm) == 0) {
            std::vector<FT_Fixed> coords(mm->num_axis);
            for (FT_UInt i = 0; i < mm->num_axis; ++i) {
                coords[i] = mm->axis[i].def;
                if (mm->axis[i].tag == FT_MAKE_TAG('w', 'g', 'h', 't')) {
                    FT_Fixed v = (FT_Fixed)weight << 16;
                    coords[i] = std::clamp(v, mm->axis[i].minimum, mm->axis[i].maximum);
                }
                if (mm->axis[i].tag == FT_MAKE_TAG('o', 'p', 's', 'z')) {
                    FT_Fixed v = (FT_Fixed)pixelSize << 16;
                    coords[i] = std::clamp(v, mm->axis[i].minimum, mm->axis[i].maximum);
                }
            }
            FT_Set_Var_Design_Coordinates(face, mm->num_axis, coords.data());
            FT_Done_MM_Var((FT_Library)library, mm);
        }
    }
    FT_Set_Pixel_Sizes(face, 0, (FT_UInt)pixelSize);
    ascent_ = (int)(face->size->metrics.ascender >> 6);
    descent_ = (int)(-face->size->metrics.descender >> 6);
    face_ = face;
}

Font::~Font() {
    if (face_) FT_Done_Face((FT_Face)face_);
}

const Glyph& Font::glyph(uint32_t cp) {
    auto it = cache_.find(cp);
    if (it != cache_.end()) return it->second;
    Glyph g;
    FT_Face face = (FT_Face)face_;
    FT_UInt idx = face ? FT_Get_Char_Index(face, cp) : 0;
    if (idx == 0) {
        for (auto& fb : fallbacks_) {
            if (fb->ok() && FT_Get_Char_Index((FT_Face)fb->face_, cp)) {
                g = fb->glyph(cp);
                return cache_.emplace(cp, std::move(g)).first->second;
            }
        }
    }
    if (face && FT_Load_Glyph(face, idx, FT_LOAD_TARGET_LIGHT) == 0 &&
        FT_Render_Glyph(face->glyph, FT_RENDER_MODE_NORMAL) == 0) {
        FT_GlyphSlot s = face->glyph;
        g.w = (int)s->bitmap.width;
        g.h = (int)s->bitmap.rows;
        g.left = s->bitmap_left;
        g.top = s->bitmap_top;
        g.advance = (int)((s->advance.x + 32) >> 6);
        g.bitmap.resize((size_t)g.w * g.h);
        for (int y = 0; y < g.h; ++y)
            std::memcpy(&g.bitmap[(size_t)y * g.w], s->bitmap.buffer + y * s->bitmap.pitch, (size_t)g.w);
    } else {
        g.advance = size_ / 3;
    }
    return cache_.emplace(cp, std::move(g)).first->second;
}

int Font::measure(std::string_view s) {
    int w = 0;
    size_t i = 0;
    while (i < s.size()) w += glyph(utf8Next(s, i)).advance;
    return w;
}

Fonts::Fonts() {
    FT_Library lib = nullptr;
    FT_Init_FreeType(&lib);
    lib_ = lib;
    interDir_ = firstExisting({"/usr/share/fonts/TTF/inter/Inter-Regular.ttf", "/usr/share/fonts/inter/Inter-Regular.ttf"});
    if (!interDir_.empty()) interDir_ = interDir_.substr(0, interDir_.rfind('/'));
    sansPath_ = firstExisting({"/usr/share/fonts/ryuos/InterVariable.ttf", "/usr/share/fonts/inter/InterVariable.ttf",
                               "/usr/share/fonts/inter/Inter-Variable.ttf", "/usr/share/fonts/TTF/InterVariable.ttf",
                               "/usr/share/fonts/OTF/Inter-Regular.otf", "/usr/share/fonts/inter/Inter-Regular.otf",
                               "/usr/share/fonts/TTF/DejaVuSans.ttf", "/usr/share/fonts/dejavu/DejaVuSans.ttf"});
    monoPath_ = firstExisting({"/usr/share/fonts/TTF/DejaVuSansMono.ttf", "/usr/share/fonts/dejavu/DejaVuSansMono.ttf"});
    symbolPath_ = firstExisting({"/usr/share/fonts/TTF/DejaVuSans.ttf", "/usr/share/fonts/dejavu/DejaVuSans.ttf"});
}

Fonts::~Fonts() {
    cache_.clear();
    if (lib_) FT_Done_FreeType((FT_Library)lib_);
}

std::unique_ptr<Font> Fonts::make(const std::string& path, int size, int weight) {
    auto f = std::make_unique<Font>(lib_, path, size, weight);
    if (!symbolPath_.empty() && symbolPath_ != path)
        f->fallbacks_.push_back(std::make_unique<Font>(lib_, symbolPath_, size, 400));
    return f;
}

// Static font families (Inter ships one file per weight on Void).
std::string Fonts::sansFor(int weight, int size) const {
    if (!interDir_.empty()) {
        static const char* names[] = {"Thin", "ExtraLight", "Light", "Regular", "Medium", "SemiBold", "Bold", "ExtraBold", "Black"};
        int idx = std::clamp((weight + 50) / 100 - 1, 0, 8);
        for (const char* fam : {size >= 20 ? "InterDisplay-" : "Inter-", "Inter-"}) {
            std::string p = interDir_ + "/" + fam + names[idx] + ".ttf";
            if (exists(p)) return p;
        }
    }
    return sansPath_;
}

Font& Fonts::ui(int size, int weight) {
    int key = size * 10000 + weight;
    auto it = cache_.find(key);
    if (it != cache_.end()) return *it->second;
    return *cache_.emplace(key, make(sansFor(weight, size), size, weight)).first->second;
}

Font& Fonts::mono(int size) {
    int key = -size;
    auto it = cache_.find(key);
    if (it != cache_.end()) return *it->second;
    return *cache_.emplace(key, make(monoPath_.empty() ? sansPath_ : monoPath_, size, 400)).first->second;
}

}  // namespace ryu
