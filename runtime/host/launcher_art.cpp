// The launcher's pictures and font from the disc (see launcher_art.h):
// - nxeart, the dashboard's art package (STFS): nxebg.jpg, a 1920x1080 picture.
// - TITLE_PL.xxx: the title screen's texture (tiled DXT5 on black), whose upper part is the logo.
// - UI_Fontlib_INT_SF.xxx: a Scaleform movie with the menus' vector fonts (DefineFont3), written
//   as TrueType: both draw with quadratic curves, so the outlines are the game's own.
#include "host/launcher_art.h"

#include "gpu/disc_shaders.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <fstream>
#include <map>
#include <stdexcept>
#include <system_error>

namespace lc::host::launcher_art {
namespace {

using Bytes = std::vector<uint8_t>;

struct Failure : std::runtime_error {
    using std::runtime_error::runtime_error;
};
void need(bool condition, const char* what) {
    if (!condition) throw Failure(what);
}

// ---- reading -------------------------------------------------------------------------------

uint32_t be32(const Bytes& d, size_t p) {
    need(p + 4 <= d.size(), "read past the end");
    return uint32_t(d[p]) << 24 | uint32_t(d[p + 1]) << 16 | uint32_t(d[p + 2]) << 8 | d[p + 3];
}
uint32_t le16(const Bytes& d, size_t p) {
    need(p + 2 <= d.size(), "read past the end");
    return uint32_t(d[p]) | uint32_t(d[p + 1]) << 8;
}
uint32_t le32(const Bytes& d, size_t p) { return le16(d, p) | le16(d, p + 2) << 16; }

// ---- writing -------------------------------------------------------------------------------

void put16(Bytes& out, int value) {
    out.push_back(uint8_t(value >> 8));
    out.push_back(uint8_t(value));
}
void put32(Bytes& out, uint32_t value) {
    put16(out, int(value >> 16));
    put16(out, int(value & 0xFFFF));
}

// Complete or not at all: the launcher never sees half a file.
void save(const std::filesystem::path& path, const Bytes& bytes) {
    auto part = path;
    part += ".tmp";
    std::error_code error;
    {
        std::ofstream file(part, std::ios::binary | std::ios::trunc);
        file.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
        file.close();
        if (!file) {
            std::filesystem::remove(part, error);
            throw Failure("cannot be saved");
        }
    }
    std::filesystem::rename(part, path, error);
    need(!error, "cannot be saved");
}

uint32_t crc32(const uint8_t* data, size_t size) {
    static const std::array<uint32_t, 256> table = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            t[i] = c;
        }
        return t;
    }();
    uint32_t crc = ~0u;
    for (size_t i = 0; i < size; ++i) crc = table[(crc ^ data[i]) & 255] ^ (crc >> 8);
    return ~crc;
}

void chunk(Bytes& out, const char* name, const Bytes& data) {
    put32(out, uint32_t(data.size()));
    const size_t start = out.size();
    out.insert(out.end(), name, name + 4);
    out.insert(out.end(), data.begin(), data.end());
    put32(out, crc32(&out[start], out.size() - start));
}

struct Picture {
    int width = 0, height = 0;
    Bytes rgba;
    uint8_t* at(int x, int y) { return &rgba[(size_t(y) * size_t(width) + size_t(x)) * 4]; }
};

// Stored, not packed: the file is read once from this PC's disk, and no library is needed.
Bytes png(const Picture& picture) {
    Bytes raw;
    const size_t row = size_t(picture.width) * 4;
    raw.reserve((row + 1) * size_t(picture.height));
    for (int y = 0; y < picture.height; ++y) {
        raw.push_back(0);  // no row filter
        const auto at = picture.rgba.begin() + std::ptrdiff_t(row * size_t(y));
        raw.insert(raw.end(), at, at + std::ptrdiff_t(row));
    }
    Bytes data{0x78, 0x01};
    for (size_t at = 0; at < raw.size();) {
        const size_t part = (std::min)(raw.size() - at, size_t(65535));
        data.push_back(at + part == raw.size());
        data.push_back(uint8_t(part)), data.push_back(uint8_t(part >> 8));
        data.push_back(uint8_t(~part)), data.push_back(uint8_t(~part >> 8));
        data.insert(data.end(), raw.begin() + std::ptrdiff_t(at), raw.begin() + std::ptrdiff_t(at + part));
        at += part;
    }
    uint32_t a = 1, b = 0;
    for (const uint8_t byte : raw) a = (a + byte) % 65521, b = (b + a) % 65521;
    put32(data, b << 16 | a);
    Bytes out{0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'}, header;
    put32(header, uint32_t(picture.width));
    put32(header, uint32_t(picture.height));
    header.insert(header.end(), {uint8_t(8), uint8_t(6), uint8_t(0), uint8_t(0), uint8_t(0)});
    chunk(out, "IHDR", header);
    chunk(out, "IDAT", data);
    chunk(out, "IEND", {});
    return out;
}

// ---- nxeart (STFS) ---------------------------------------------------------------------------

Bytes stfsFile(const Bytes& package, const std::string& name) {
    need(package.size() > 0xD000 && (!std::memcmp(package.data(), "PIRS", 4) || !std::memcmp(package.data(), "LIVE", 4)),
         "not an art package");
    // Read-only packages: one hash block before every 170 data blocks (and one before every 170 of those).
    const auto block = [](size_t index) {
        return 0xC000 + (index + index / 170 + (index >= 170 ? index / 28900 + 1 : 0)) * 0x1000;
    };
    for (size_t entry = 0xC000; entry < 0xD000; entry += 0x40) {
        const size_t length = package[entry + 0x28] & 0x3F;
        if (!length || length > 0x28) break;
        if (std::string(reinterpret_cast<const char*>(&package[entry]), length) != name) continue;
        const size_t first = package[entry + 0x2F] | size_t(package[entry + 0x30]) << 8 | size_t(package[entry + 0x31]) << 16;
        const size_t size = be32(package, entry + 0x34);
        need(size > 0 && size <= package.size(), "bad size in the art package");
        Bytes out;
        out.reserve(size);
        for (size_t i = first; out.size() < size; ++i) {
            const size_t at = block(i), part = (std::min)(size - out.size(), size_t(0x1000));
            need(at + part <= package.size(), "the art package is cut off");
            out.insert(out.end(), package.begin() + std::ptrdiff_t(at), package.begin() + std::ptrdiff_t(at + part));
        }
        return out;
    }
    throw Failure("no picture in the art package");
}

// ---- packages (UE3, big-endian; the layout is described in thong_mode.cpp) ----------------------

struct Package {
    Bytes d;
    std::vector<std::string> names;
    std::vector<int32_t> importNames;
    struct Export {
        int32_t cls = 0, name = 0;
        size_t size = 0, offset = 0;
    };
    std::vector<Export> exports;

    int32_t i32(size_t p) const { return int32_t(be32(d, p)); }
    const std::string& name(size_t p) const {
        const uint32_t index = be32(d, p);
        need(index < names.size(), "bad name");
        return names[index];
    }
    std::string string(size_t& p) const {
        const int32_t n = i32(p);
        p += 4;
        std::string out;
        if (n > 0) {
            need(p + size_t(n) <= d.size(), "bad string");
            out.assign(reinterpret_cast<const char*>(&d[p]), size_t(n) - 1);
            p += size_t(n);
        } else {
            p += size_t(-int64_t(n)) * 2;
        }
        return out;
    }

    explicit Package(const Bytes& file) : d(gpu::unpackPackage(file)) {
        need(!d.empty(), "package does not decompress");
        size_t p = 12;
        string(p);
        p += 4;
        const uint32_t nameCount = be32(d, p), exportCount = be32(d, p + 8), importCount = be32(d, p + 16);
        size_t at = be32(d, p + 4);
        need(nameCount < 1u << 20 && exportCount < 1u << 20 && importCount < 1u << 20, "bad package");
        for (uint32_t i = 0; i < nameCount; ++i, at += 8) names.push_back(string(at));
        at = be32(d, p + 20);
        for (uint32_t i = 0; i < importCount; ++i) importNames.push_back(i32(at + 28 * size_t(i) + 20));
        at = be32(d, p + 12);
        for (uint32_t i = 0; i < exportCount; ++i) {
            exports.push_back({i32(at), i32(at + 12), be32(d, at + 32), be32(d, at + 36)});
            at += 48 + 4 * size_t(be32(d, at + 44)) + 20;
        }
    }
    const Export& find(const char* objectName, const char* className) const {
        for (const Export& e : exports) {
            const size_t import = size_t(-int64_t(e.cls)) - 1;
            if (e.cls >= 0 || import >= importNames.size()) continue;
            const size_t cls = size_t(importNames[import]), object = size_t(e.name);
            if (cls < names.size() && object < names.size() && names[cls] == className && names[object] == objectName) {
                need(e.offset + e.size <= d.size(), "export outside the package");
                return e;
            }
        }
        throw Failure("missing from its package");
    }
    // Integer properties of an export; returns the position after the list.
    size_t properties(size_t p, std::map<std::string, int32_t>& integers, std::string& format) const {
        for (int i = 0; i < 256; ++i) {
            const std::string& key = name(p);
            if (key == "None") return p + 8;
            const std::string& type = name(p + 8);
            const size_t size = be32(d, p + 16);
            size_t value = p + 24;
            if (type == "ByteProperty") {  // the enumeration's name first
                value += 8;
                if (key == "Format" && size == 8) format = name(value);
            } else if (type == "BoolProperty" && size == 0) {
                value += 1;
            } else if (type == "IntProperty") {
                integers[key] = i32(value);
            }
            p = value + size;
        }
        throw Failure("bad properties");
    }
};

// ---- the logo --------------------------------------------------------------------------------

// Position of a 4x4 block in a tiled Xbox 360 texture of 16-byte blocks.
size_t tiledBlock(size_t x, size_t y, size_t width) {
    const size_t aligned = (width + 31) & ~size_t(31);
    const size_t macro = ((x >> 5) + (y >> 5) * (aligned >> 5)) << 11;
    const size_t micro = ((x & 7) + ((y & 6) << 2)) << 4;
    const size_t offset = macro + ((micro & ~size_t(15)) << 1) + (micro & 15) + ((y & 8) << 7) + ((y & 1) << 4);
    return (((offset & ~size_t(511)) << 3) + ((offset & 448) << 2) + (offset & 63) + ((y & 16) << 7) +
            (((((y & 8) >> 2) + (x >> 3)) & 3) << 6)) >> 4;
}

// The colors of a DXT5 block (the texture's alpha is 1 everywhere the picture is).
void decodeBlock(const uint8_t* s, Picture& out, int x0, int y0) {
    const auto word = [&](int i) { return unsigned(s[i]) << 8 | s[i + 1]; };  // the console's byte order
    const unsigned c0 = word(8), c1 = word(10), bits[2] = {word(12), word(14)};
    int color[4][3];
    const auto expand = [](unsigned c, int* rgb) {
        const int r = c >> 11 & 31, g = c >> 5 & 63, b = c & 31;
        rgb[0] = r << 3 | r >> 2, rgb[1] = g << 2 | g >> 4, rgb[2] = b << 3 | b >> 2;
    };
    expand(c0, color[0]);
    expand(c1, color[1]);
    for (int k = 0; k < 3; ++k) {
        color[2][k] = (2 * color[0][k] + color[1][k]) / 3;
        color[3][k] = (color[0][k] + 2 * color[1][k]) / 3;
    }
    for (int i = 0; i < 16; ++i) {
        const int* c = color[bits[i / 8] >> (i % 8 * 2) & 3];
        uint8_t* p = out.at(x0 + i % 4, y0 + i / 4);
        for (int k = 0; k < 3; ++k) p[k] = uint8_t(c[k]);
        p[3] = 255;
    }
}

Picture titleTexture(const Package& package) {
    const auto& e = package.find("TX_UI_StartLogo_v01", "Texture2D");
    std::map<std::string, int32_t> values;
    std::string format;
    size_t p = package.properties(e.offset + 4, values, format);
    Picture picture;
    picture.width = values["SizeX"], picture.height = values["SizeY"];
    need(format == "PF_DXT5" && picture.width == 1024 && picture.height == 1024, "an unknown title picture");
    // Source art (bulk, empty), the mip count, then the first mip's bulk header:
    // flags, count, size on disk, file offset.
    const size_t size = be32(package.d, p + 28), offset = be32(package.d, p + 32);
    need(be32(package.d, p + 16) >= 1 && size == 1024 * 1024 && offset + size <= package.d.size(), "an unknown title picture");
    picture.rgba.resize(size_t(picture.width) * size_t(picture.height) * 4);
    for (int y = 0; y < picture.height / 4; ++y)
        for (int x = 0; x < picture.width / 4; ++x)
            decodeBlock(&package.d[offset + tiledBlock(size_t(x), size_t(y), size_t(picture.width / 4)) * 16], picture, x * 4, y * 4);
    return picture;
}

// The logo above the copyright lines, cut out of its black: dark pixels turn see-through, the
// lettering stays solid, and its soft edges and the rainbow's glow fade.
Picture logo(Picture texture) {
    constexpr int kBottom = 540;  // the copyright lines start at 575
    int x0 = texture.width, y0 = kBottom, x1 = 0, y1 = 0;
    for (int y = 4; y < kBottom; ++y)  // the first rows are a line of the texture's edge
        for (int x = 4; x < texture.width - 4; ++x) {
            uint8_t* p = texture.at(x, y);
            const int brightest = (std::max)({p[0], p[1], p[2]});
            const int alpha = (std::min)(255, (std::max)(0, brightest - 6) * 3);
            for (int k = 0; k < 3; ++k) p[k] = uint8_t(alpha ? (std::min)(255, p[k] * 255 / alpha) : 0);
            p[3] = uint8_t(alpha);
            if (alpha < 24) continue;
            x0 = (std::min)(x0, x), y0 = (std::min)(y0, y);
            x1 = (std::max)(x1, x + 1), y1 = (std::max)(y1, y + 1);
        }
    need(x1 - x0 > 200 && y1 - y0 > 100, "the title picture has no logo");
    Picture out;
    out.width = x1 - x0, out.height = y1 - y0;
    for (int y = y0; y < y1; ++y) out.rgba.insert(out.rgba.end(), texture.at(x0, y), texture.at(x0, y) + out.width * 4);
    return out;
}

// ---- the menu font ---------------------------------------------------------------------------

struct Point {
    int x, y;
    bool on;
};
using Contour = std::vector<Point>;

struct Bits {
    const Bytes& d;
    size_t at;  // in bits
    uint32_t get(int count) {
        uint32_t value = 0;
        for (int i = 0; i < count; ++i, ++at) {
            need(at / 8 < d.size(), "a letter is cut off");
            value = value << 1 | (d[at / 8] >> (7 - at % 8) & 1);
        }
        return value;
    }
    int sign(int count) {
        const uint32_t value = get(count);
        return count && value >> (count - 1) ? int(value) - (1 << count) : int(value);
    }
};

// A SWF glyph shape: straight and quadratic edges, y downwards.
std::vector<Contour> shape(const Bytes& movie, size_t start) {
    Bits in{movie, start * 8};
    const int fillBits = int(in.get(4)), lineBits = int(in.get(4));
    std::vector<Contour> contours;
    int x = 0, y = 0;
    const auto point = [&](bool on) {
        if (contours.empty()) contours.push_back({{0, 0, true}});
        contours.back().push_back({x, y, on});
    };
    for (int guard = 0; guard < 20000; ++guard) {
        if (!in.get(1)) {
            const uint32_t flags = in.get(5);
            if (!flags) return contours;
            need(!(flags & 0x10), "a letter has its own colors");
            if (flags & 1) {
                const int n = int(in.get(5));
                x = in.sign(n), y = in.sign(n);
                contours.push_back({{x, y, true}});
            }
            if (flags & 2) in.get(fillBits);
            if (flags & 4) in.get(fillBits);
            if (flags & 8) in.get(lineBits);
            continue;
        }
        const bool straight = in.get(1);
        const int n = int(in.get(4)) + 2;
        if (!straight) {
            x += in.sign(n), y += in.sign(n);
            point(false);
            x += in.sign(n), y += in.sign(n);
        } else if (in.get(1)) {
            x += in.sign(n), y += in.sign(n);
        } else if (in.get(1)) {
            y += in.sign(n);
        } else {
            x += in.sign(n);
        }
        point(true);
    }
    throw Failure("a letter does not end");
}

struct Glyph {
    int advance = 0, left = 0;
    std::array<int, 4> box{};  // x min, y min, x max, y max
    size_t points = 0, contours = 0;
    Bytes data;
};

// DefineFont3 letters are drawn 20480 units to the em; a tenth of that is TrueType's usual 2048.
constexpr int kUnits = 2048, kScale = 10;
int scaled(int value) { return int(std::lround(double(value) / kScale)); }

Glyph outline(const std::vector<Contour>& source) {
    Glyph glyph;
    std::vector<Contour> contours;
    for (const Contour& traced : source) {
        Contour points;
        for (const Point& p : traced) {
            const Point at{scaled(p.x), -scaled(p.y), p.on};
            if (points.empty() || points.back().x != at.x || points.back().y != at.y) points.push_back(at);
        }
        while (points.size() > 1 && points.back().x == points.front().x && points.back().y == points.front().y) points.pop_back();
        if (points.size() >= 3) contours.push_back(std::move(points));
    }
    if (contours.empty()) return glyph;
    auto& box = glyph.box;
    box = {1 << 20, 1 << 20, -(1 << 20), -(1 << 20)};
    for (const auto& contour : contours)
        for (const Point& p : contour) {
            box[0] = (std::min)(box[0], p.x), box[1] = (std::min)(box[1], p.y);
            box[2] = (std::max)(box[2], p.x), box[3] = (std::max)(box[3], p.y);
        }
    glyph.left = box[0];
    glyph.contours = contours.size();
    Bytes& out = glyph.data;
    put16(out, int(contours.size()));
    for (const int edge : box) put16(out, edge);
    for (const auto& contour : contours) {
        glyph.points += contour.size();
        put16(out, int(glyph.points) - 1);
    }
    put16(out, 0);  // no instructions
    for (const auto& contour : contours)
        for (const Point& p : contour) out.push_back(uint8_t(p.on));
    int last = 0;
    for (const auto& contour : contours)
        for (const Point& p : contour) put16(out, p.x - last), last = p.x;
    last = 0;
    for (const auto& contour : contours)
        for (const Point& p : contour) put16(out, p.y - last), last = p.y;
    while (out.size() % 4) out.push_back(0);
    return glyph;
}

// A font of the game's font movie as a TrueType file.
Bytes font(const Package& package, const std::string& wanted) {
    const auto& e = package.find("gfxfontlib", "SwfMovie");
    const Bytes object(package.d.begin() + std::ptrdiff_t(e.offset), package.d.begin() + std::ptrdiff_t(e.offset + e.size));
    static const char magic[] = {'G', 'F', 'X', 8};
    const auto found = std::search(object.begin(), object.end(), std::begin(magic), std::end(magic));
    need(found != object.end(), "no font movie");
    const Bytes movie(found, object.end());
    const size_t movieEnd = (std::min)(size_t(le32(movie, 4)), movie.size());
    size_t at = 8 + (5 + 4 * size_t(movie[8] >> 3) + 7) / 8 + 4;  // header, stage size, rate, frames
    size_t body = 0;
    while (!body && at + 2 <= movieEnd) {
        const uint32_t tag = le16(movie, at);
        size_t length = tag & 63;
        at += 2;
        if (length == 63) length = le32(movie, at), at += 4;
        need(at + length <= movieEnd, "the font movie is cut off");
        if (tag >> 6 == 75 && length > 5) {
            const size_t nameLength = movie[at + 4];
            need(at + 5 + nameLength <= movieEnd, "the font movie is cut off");
            if (std::string(reinterpret_cast<const char*>(&movie[at + 5]), nameLength).c_str() == wanted) body = at;
        }
        at += length;
    }
    need(body != 0, "the menu font is missing");
    const uint8_t flags = movie[body + 2];
    need((flags & 0x84) == 0x84, "an unknown kind of font");  // with a layout and 16-bit characters
    const bool wide = flags & 8;
    size_t p = body + 5 + movie[body + 4];
    const size_t count = le16(movie, p);
    p += 2;
    const size_t offsets = p;
    const auto offset = [&](size_t i) { return offsets + (wide ? le32(movie, p + i * 4) : le16(movie, p + i * 2)); };
    const size_t codes = offset(count), advances = codes + count * 2 + 6;

    // Glyph 0 (a character the font lacks) is empty; then the letters, in order of their characters.
    std::vector<Glyph> glyphs(1);
    glyphs[0].advance = kUnits / 2;
    std::vector<std::pair<int, int>> characters;  // character, glyph
    int capital = 0;
    for (size_t i = 0; i < count; ++i) {
        const int character = int(le16(movie, codes + i * 2));
        if (character < ' ' || character >= 0xFFFF || (!characters.empty() && character <= characters.back().first)) continue;
        Glyph glyph = outline(shape(movie, offset(i)));
        glyph.advance = scaled(int16_t(le16(movie, advances + i * 2)));
        need(glyph.data.size() || character == ' ' || character == 0xA0 || character > 0x7E, "an empty letter");
        if (character == 'H') capital = glyph.box[3];
        characters.push_back({character, int(glyphs.size())});
        glyphs.push_back(std::move(glyph));
    }
    need(capital > 0 && characters.size() > 60, "the menu font has too few letters");

    std::array<int, 4> box{};
    int widest = 0;
    int64_t total = 0;
    size_t points = 0, contours = 0;
    for (const Glyph& g : glyphs) {
        for (size_t i = 0; i < 2; ++i) box[i] = (std::min)(box[i], g.box[i]), box[i + 2] = (std::max)(box[i + 2], g.box[i + 2]);
        widest = (std::max)(widest, g.advance), total += g.advance;
        points = (std::max)(points, g.points), contours = (std::max)(contours, g.contours);
    }
    const int ascent = (std::max)(capital * 5 / 4, kUnits * 4 / 5), descent = -kUnits / 4;

    std::map<std::string, Bytes> tables;
    Bytes& glyf = tables["glyf"];
    Bytes& loca = tables["loca"];
    Bytes& hmtx = tables["hmtx"];
    for (const Glyph& g : glyphs) {
        put32(loca, uint32_t(glyf.size()));
        glyf.insert(glyf.end(), g.data.begin(), g.data.end());
        put16(hmtx, g.advance), put16(hmtx, g.left);
    }
    put32(loca, uint32_t(glyf.size()));

    Bytes& head = tables["head"];
    put32(head, 0x00010000), put32(head, 0x00010000), put32(head, 0), put32(head, 0x5F0F3CF5);
    put16(head, 3), put16(head, kUnits);
    for (int i = 0; i < 4; ++i) put32(head, 0);  // dates: not given
    for (const int edge : box) put16(head, edge);
    put16(head, 0), put16(head, 8), put16(head, 2), put16(head, 1), put16(head, 0);

    Bytes& hhea = tables["hhea"];
    put32(hhea, 0x00010000), put16(hhea, ascent), put16(hhea, descent), put16(hhea, 0), put16(hhea, widest);
    put16(hhea, 0), put16(hhea, 0), put16(hhea, box[2]), put16(hhea, 1);
    for (int i = 0; i < 7; ++i) put16(hhea, 0);
    put16(hhea, int(glyphs.size()));

    Bytes& maxp = tables["maxp"];
    put32(maxp, 0x00010000), put16(maxp, int(glyphs.size())), put16(maxp, int(points)), put16(maxp, int(contours));
    put16(maxp, 0), put16(maxp, 0), put16(maxp, 2);
    for (int i = 0; i < 8; ++i) put16(maxp, 0);

    Bytes& os2 = tables["OS/2"];
    put16(os2, 4), put16(os2, int(total / int64_t(glyphs.size()))), put16(os2, 400), put16(os2, 5), put16(os2, 0);
    for (const int v : {650, 600, 0, 75, 650, 600, 0, 350, 50, 300}) put16(os2, v * kUnits / 1000);
    put16(os2, 0);                                  // family class
    os2.insert(os2.end(), size_t(10), uint8_t(0));  // panose
    put32(os2, 3);                                  // Basic Latin, Latin-1
    for (int i = 0; i < 3; ++i) put32(os2, 0);
    for (const char c : {'N', 'O', 'N', 'E'}) os2.push_back(uint8_t(c));
    put16(os2, 0x40), put16(os2, characters.front().first), put16(os2, characters.back().first);
    put16(os2, ascent), put16(os2, descent), put16(os2, 0), put16(os2, ascent), put16(os2, -descent);
    put32(os2, 1), put32(os2, 0);  // Latin 1
    put16(os2, capital * 7 / 10), put16(os2, capital), put16(os2, 0), put16(os2, ' '), put16(os2, 1);

    // Characters to glyphs: one segment for each character, and the closing one.
    Bytes& cmap = tables["cmap"];
    const int segments = int(characters.size()) + 1;
    int power = 1, shift = 0;
    while (power * 2 <= segments) power *= 2, ++shift;
    put16(cmap, 0), put16(cmap, 2);
    put16(cmap, 0), put16(cmap, 3), put32(cmap, 20);
    put16(cmap, 3), put16(cmap, 1), put32(cmap, 20);
    put16(cmap, 4), put16(cmap, 16 + segments * 8), put16(cmap, 0);
    put16(cmap, segments * 2), put16(cmap, power * 2), put16(cmap, shift), put16(cmap, (segments - power) * 2);
    for (const auto& c : characters) put16(cmap, c.first);
    put16(cmap, 0xFFFF), put16(cmap, 0);
    for (const auto& c : characters) put16(cmap, c.first);
    put16(cmap, 0xFFFF);
    for (const auto& c : characters) put16(cmap, c.second - c.first);
    put16(cmap, 1);
    for (int i = 0; i < segments; ++i) put16(cmap, 0);

    Bytes& name = tables["name"];
    const std::vector<std::pair<int, std::string>> names = {
        {1, "Lollipop Chainsaw Menu"}, {2, "Regular"}, {3, "Lollipop Chainsaw Menu, made from the player's disc"},
        {4, "Lollipop Chainsaw Menu"}, {5, "Version 1.0"}, {6, "LollipopChainsawMenu"}};
    put16(name, 0), put16(name, int(names.size())), put16(name, 6 + 12 * int(names.size()));
    int text = 0;
    for (const auto& [id, value] : names) {
        put16(name, 3), put16(name, 1), put16(name, 0x409), put16(name, id), put16(name, int(value.size()) * 2), put16(name, text);
        text += int(value.size()) * 2;
    }
    for (const auto& item : names)
        for (const char c : item.second) put16(name, c);

    Bytes& post = tables["post"];
    put32(post, 0x00030000), put32(post, 0), put16(post, -200), put16(post, 100);
    for (int i = 0; i < 5; ++i) put32(post, 0);

    const auto sum = [](const Bytes& data) {
        uint32_t value = 0;
        for (size_t i = 0; i < data.size(); ++i) value += uint32_t(data[i]) << (24 - 8 * (i % 4));
        return value;
    };
    Bytes out;
    const int tableCount = int(tables.size());
    power = 1, shift = 0;
    while (power * 2 <= tableCount) power *= 2, ++shift;
    put32(out, 0x00010000), put16(out, tableCount), put16(out, power * 16), put16(out, shift), put16(out, (tableCount - power) * 16);
    size_t position = 12 + 16 * size_t(tableCount), headAt = 0;
    for (const auto& [tag, data] : tables) {  // a std::map: in the order of their tags
        for (const char c : tag) out.push_back(uint8_t(c));
        put32(out, sum(data)), put32(out, uint32_t(position)), put32(out, uint32_t(data.size()));
        if (tag == "head") headAt = position;
        position += (data.size() + 3) & ~size_t(3);
    }
    for (const auto& item : tables) {
        out.insert(out.end(), item.second.begin(), item.second.end());
        while (out.size() % 4) out.push_back(0);
    }
    const uint32_t adjust = 0xB1B0AFBAu - sum(out);
    for (size_t i = 0; i < 4; ++i) out[headAt + 8 + i] = uint8_t(adjust >> (24 - 8 * i));
    return out;
}

}  // namespace

bool write(const ReadFile& read, const std::filesystem::path& folder, std::string& problem) {
    std::error_code error;
    std::filesystem::create_directories(folder, error);
    problem.clear();
    const auto make = [&](const char* what, const char* source, const char* target, const std::function<Bytes(const Bytes&)>& convert) {
        try {
            Bytes file;
            need(read(source, file), "its file is not on the disc");
            save(folder / target, convert(file));
        } catch (const std::exception& reason) {
            if (!problem.empty()) problem += " ";
            problem += std::string(what) + " could not be made (" + reason.what() + ").";
        }
    };
    make("The background", "nxeart", "background.jpg", [](const Bytes& file) {
        Bytes picture = stfsFile(file, "nxebg.jpg");
        need(picture.size() > 4 && picture[0] == 0xFF && picture[1] == 0xD8, "not a picture");
        return picture;
    });
    make("The logo", "AshGame/CookedXbox360/TITLE_PL.xxx", "logo.png",
         [](const Bytes& file) { return png(logo(titleTexture(Package(file)))); });
    make("The menu font", "AshGame/CookedXbox360/UI_Fontlib_INT_SF.xxx", "menu.ttf",
         [](const Bytes& file) { return font(Package(file), "CCJoeKubert"); });
    return problem.empty();
}

}  // namespace lc::host::launcher_art
