// FreeType text with a per-font glyph cache (grayscale AA).
#pragma once
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace ryu {

struct Glyph {
    int w = 0, h = 0, left = 0, top = 0, advance = 0;
    std::vector<uint8_t> bitmap;
};

class Font {
public:
    Font(void* library, const std::string& path, int pixelSize, int weight);
    ~Font();
    Font(const Font&) = delete;
    Font& operator=(const Font&) = delete;

    bool ok() const { return face_ != nullptr; }
    const Glyph& glyph(uint32_t cp);
    int measure(std::string_view s);
    int ascent() const { return ascent_; }
    int descent() const { return descent_; }
    int lineHeight() const { return ascent_ + descent_; }
    int size() const { return size_; }

private:
    void* face_ = nullptr;  // FT_Face
    int size_;
    int ascent_ = 0, descent_ = 0;
    std::unordered_map<uint32_t, Glyph> cache_;
    std::vector<std::unique_ptr<Font>> fallbacks_;
    friend class Fonts;
};

// Owns the FreeType library and the fonts the shell uses.
class Fonts {
public:
    Fonts();
    ~Fonts();
    Font& ui(int size, int weight = 400);  // Inter (or fallback sans)
    Font& mono(int size);                  // monospace

private:
    void* lib_ = nullptr;  // FT_Library
    std::string sansPath_, monoPath_, symbolPath_, interDir_;
    std::string sansFor(int weight, int size) const;
    std::unordered_map<int, std::unique_ptr<Font>> cache_;
    std::unique_ptr<Font> make(const std::string& path, int size, int weight);
};

}  // namespace ryu
