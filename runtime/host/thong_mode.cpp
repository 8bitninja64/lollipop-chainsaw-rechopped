// Thong Mode (see thong_mode.h): rebuilds the uniform's package from the player's disc.
//
// Packages are UE3 (file version 813, licensee 8) cooked for Xbox 360, big-endian. The rebuilt
// costume00.xxx is stored uncompressed and keeps every original export at its original byte
// offset (inline bulk data records absolute file offsets); new export data, the grown name
// table, export table and depends map go after it, and only the summary changes. The disc's
// file tables (Xbox360TOC*.txt) give each file's size and the game trusts them (a larger file
// with the old size is a disc read error), so they are served patched. With Thong Mode off the
// same path serves the original package uncompressed and padded to the same size, so the
// switch needs no restart.
//
// For each of the uniform's meshes (gameplay SK_CH_Main_Juliet, cutscenes SK_CH_Main_Juliet_Cine)
// and the matching bikini mesh (..._Cos22):
// - the shorts are the uniform's cloth island between the waist and the thighs; they go;
// - the uniform has no skin under them, so the bikini body's triangles not covered by the
//   uniform's skin are added (its body is sculpted slightly differently: the patch's open edge is
//   pulled onto the uniform skin's waist and thigh edges, the rest follows smoothly);
// - the bikini bottoms (the bikini's skin-material pieces below the waist) ride on the same
//   displacement;
// - both new pieces keep the bikini outfit's materials, copied into the package with their
//   textures (the texture data stays in Textures.tfc on the disc; the copies point there).
#include "host/thong_mode.h"

#include "gpu/disc_shaders.h"
#include "host/settings.h"
#include "kernel/filesystem.h"
#include "kernel/kernel.h"
#include "kernel/xdvdfs.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <numeric>
#include <set>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

namespace lc::thong_mode {
namespace {

constexpr const char* kVersion = "thong-mode 1";
constexpr const char* kUniformPath = "AshGame/CookedXbox360/costume00.xxx";
constexpr const char* kBikiniPath = "AshGame/CookedXbox360/costume22.xxx";

using Bytes = std::vector<uint8_t>;

struct Failure : std::runtime_error {
    using std::runtime_error::runtime_error;
};
#define TM_CHECK(condition, what) \
    do { \
        if (!(condition)) throw Failure(what); \
    } while (0)

uint32_t rd32(const Bytes& d, size_t p) {
    TM_CHECK(p + 4 <= d.size(), "read past the end");
    return uint32_t(d[p]) << 24 | uint32_t(d[p + 1]) << 16 | uint32_t(d[p + 2]) << 8 | d[p + 3];
}
int32_t rdi(const Bytes& d, size_t p) { return int32_t(rd32(d, p)); }
uint16_t rd16(const Bytes& d, size_t p) {
    TM_CHECK(p + 2 <= d.size(), "read past the end");
    return uint16_t(d[p] << 8 | d[p + 1]);
}
uint64_t rd64(const Bytes& d, size_t p) { return uint64_t(rd32(d, p)) << 32 | rd32(d, p + 4); }
float rdf(const Bytes& d, size_t p) {
    const uint32_t v = rd32(d, p);
    float f;
    std::memcpy(&f, &v, 4);
    return f;
}
void put32(Bytes& d, uint32_t v) {
    d.push_back(uint8_t(v >> 24)); d.push_back(uint8_t(v >> 16)); d.push_back(uint8_t(v >> 8)); d.push_back(uint8_t(v));
}
void put16(Bytes& d, uint16_t v) { d.push_back(uint8_t(v >> 8)); d.push_back(uint8_t(v)); }
void put64(Bytes& d, uint64_t v) { put32(d, uint32_t(v >> 32)); put32(d, uint32_t(v)); }
void putf(Bytes& d, float f) {
    uint32_t v;
    std::memcpy(&v, &f, 4);
    put32(d, v);
}
void set32(Bytes& d, size_t p, uint32_t v) {
    d[p] = uint8_t(v >> 24); d[p + 1] = uint8_t(v >> 16); d[p + 2] = uint8_t(v >> 8); d[p + 3] = uint8_t(v);
}
void append(Bytes& d, const Bytes& s, size_t from, size_t to) {
    TM_CHECK(from <= to && to <= s.size(), "copy past the end");
    d.insert(d.end(), s.begin() + from, s.begin() + to);
}

// ---- package -------------------------------------------------------------------------------

struct Export {
    int32_t cls = 0, super = 0, outer = 0, name = 0, number = 0, archetype = 0;
    uint64_t flags = 0;
    int32_t size = 0, offset = 0;
    uint32_t exportFlags = 0;
    std::vector<int32_t> generations;
    std::array<uint8_t, 16> guid{};
    uint32_t packageFlags = 0;
};
struct Import {
    int32_t classPackage = 0, classPackageNumber = 0, className = 0, classNameNumber = 0, outer = 0, name = 0, number = 0;
};

struct Package {
    Bytes raw, d;  // file as stored, uncompressed image
    uint32_t version = 0, headerSize = 0, flags = 0;
    uint32_t nameCount = 0, nameOffset = 0, exportCount = 0, exportOffset = 0, importCount = 0, importOffset = 0;
    uint32_t dependsOffset = 0, ieGuidsOffset = 0, importGuids = 0, exportGuids = 0, thumbnailOffset = 0;
    std::array<uint8_t, 16> guid{};
    std::vector<std::array<uint32_t, 3>> generations;
    uint32_t engineVersion = 0, cookerVersion = 0;
    size_t folderEnd = 0, afterChunks = 0, firstData = 0;
    std::vector<std::string> names;
    std::vector<uint64_t> nameFlags;
    std::vector<Import> imports;
    std::vector<Export> exports;

    std::string objName(int32_t ref) const {
        if (ref > 0) {
            const Export& e = exports.at(ref - 1);
            return names.at(e.name) + (e.number ? "_" + std::to_string(e.number - 1) : "");
        }
        if (ref < 0) return names.at(imports.at(-ref - 1).name);
        return "None";
    }
    std::string className(int32_t ref) const {
        if (ref > 0) return exports.at(ref - 1).cls ? objName(exports.at(ref - 1).cls) : "Class";
        return names.at(imports.at(-ref - 1).className);
    }
    std::string path(int32_t ref) const {
        std::vector<std::string> parts;
        while (ref) {
            parts.push_back(objName(ref));
            ref = ref > 0 ? exports.at(ref - 1).outer : imports.at(-ref - 1).outer;
        }
        std::string out;
        for (auto it = parts.rbegin(); it != parts.rend(); ++it) out += (out.empty() ? "" : ".") + *it;
        return out;
    }
    Bytes data(int32_t ref) const {
        const Export& e = exports.at(ref - 1);
        TM_CHECK(e.offset >= 0 && size_t(e.offset) + e.size <= d.size(), "export outside the package");
        return Bytes(d.begin() + e.offset, d.begin() + e.offset + e.size);
    }
    int32_t find(const std::string& name, const std::string& cls) const {
        for (size_t i = 0; i < exports.size(); ++i)
            if (objName(int32_t(i + 1)) == name && className(int32_t(i + 1)) == cls) return int32_t(i + 1);
        return 0;
    }
};

std::string readFString(const Bytes& d, size_t& p) {
    const int32_t n = rdi(d, p);
    p += 4;
    std::string s;
    if (n > 0) {
        TM_CHECK(p + n <= d.size(), "bad string");
        s.assign(reinterpret_cast<const char*>(&d[p]), size_t(n) - 1);
        p += n;
    } else if (n < 0) {
        for (int32_t i = 0; i < -n - 1; ++i) s.push_back(char(rd16(d, p + 2 * i)));
        p += size_t(-n) * 2;
    }
    return s;
}

Package parsePackage(Bytes raw) {
    Package k;
    k.raw = std::move(raw);
    const Bytes& r = k.raw;
    TM_CHECK(r.size() > 64 && rd32(r, 0) == 0x9E2A83C1, "not a package");
    k.version = rd32(r, 4);
    k.headerSize = rd32(r, 8);
    size_t p = 12;
    readFString(r, p);
    k.folderEnd = p;
    k.flags = rd32(r, p); p += 4;
    k.nameCount = rd32(r, p); k.nameOffset = rd32(r, p + 4);
    k.exportCount = rd32(r, p + 8); k.exportOffset = rd32(r, p + 12);
    k.importCount = rd32(r, p + 16); k.importOffset = rd32(r, p + 20);
    k.dependsOffset = rd32(r, p + 24);
    k.ieGuidsOffset = rd32(r, p + 28); k.importGuids = rd32(r, p + 32); k.exportGuids = rd32(r, p + 36);
    k.thumbnailOffset = rd32(r, p + 40);
    p += 44;
    std::memcpy(k.guid.data(), &r[p], 16); p += 16;
    const uint32_t gens = rd32(r, p); p += 4;
    for (uint32_t i = 0; i < gens; ++i, p += 12) k.generations.push_back({rd32(r, p), rd32(r, p + 4), rd32(r, p + 8)});
    k.engineVersion = rd32(r, p); k.cookerVersion = rd32(r, p + 4); p += 8;
    const uint32_t compression = rd32(r, p), chunks = rd32(r, p + 4);
    p += 8;
    size_t first = k.headerSize;
    for (uint32_t c = 0; c < chunks; ++c) first = (std::min)(first, size_t(rd32(r, p + 16 * c)));
    p += 16 * size_t(chunks);
    k.afterChunks = p;
    k.firstData = chunks ? first : k.headerSize;
    k.d = compression && chunks ? gpu::unpackPackage(k.raw) : k.raw;
    TM_CHECK(!k.d.empty(), "package does not decompress");
    const Bytes& d = k.d;
    p = k.nameOffset;
    for (uint32_t i = 0; i < k.nameCount; ++i) {
        k.names.push_back(readFString(d, p));
        k.nameFlags.push_back(rd64(d, p));
        p += 8;
    }
    p = k.importOffset;
    for (uint32_t i = 0; i < k.importCount; ++i, p += 28) {
        Import im;
        im.classPackage = rdi(d, p); im.classPackageNumber = rdi(d, p + 4);
        im.className = rdi(d, p + 8); im.classNameNumber = rdi(d, p + 12);
        im.outer = rdi(d, p + 16); im.name = rdi(d, p + 20); im.number = rdi(d, p + 24);
        k.imports.push_back(im);
    }
    p = k.exportOffset;
    for (uint32_t i = 0; i < k.exportCount; ++i) {
        Export e;
        e.cls = rdi(d, p); e.super = rdi(d, p + 4); e.outer = rdi(d, p + 8);
        e.name = rdi(d, p + 12); e.number = rdi(d, p + 16); e.archetype = rdi(d, p + 20);
        e.flags = rd64(d, p + 24); e.size = rdi(d, p + 32); e.offset = rdi(d, p + 36); e.exportFlags = rd32(d, p + 40);
        const int32_t n = rdi(d, p + 44);
        p += 48;
        for (int32_t g = 0; g < n; ++g, p += 4) e.generations.push_back(rdi(d, p));
        std::memcpy(e.guid.data(), &d[p], 16);
        e.packageFlags = rd32(d, p + 16);
        p += 20;
        k.exports.push_back(e);
    }
    return k;
}

void putName(Bytes& out, const std::string& name, uint64_t flags) {
    put32(out, uint32_t(name.size() + 1));
    out.insert(out.end(), name.begin(), name.end());
    out.push_back(0);
    put64(out, flags);
}

void putExport(Bytes& out, const Export& e) {
    put32(out, e.cls); put32(out, e.super); put32(out, e.outer); put32(out, e.name); put32(out, e.number);
    put32(out, e.archetype); put64(out, e.flags); put32(out, e.size); put32(out, e.offset); put32(out, e.exportFlags);
    put32(out, uint32_t(e.generations.size()));
    for (int32_t g : e.generations) put32(out, g);
    out.insert(out.end(), e.guid.begin(), e.guid.end());
    put32(out, e.packageFlags);
}

// The summary of an uncompressed copy, padded to the original data's first byte so nothing moves.
Bytes summary(const Package& k, uint32_t nameCount, uint32_t nameOffset, uint32_t exportCount, uint32_t exportOffset,
              uint32_t dependsOffset, std::array<uint32_t, 3> generation) {
    Bytes s;
    put32(s, 0x9E2A83C1); put32(s, k.version); put32(s, k.headerSize);
    append(s, k.raw, 12, k.folderEnd);
    put32(s, k.flags & ~0x02000000u);  // not PKG_StoreCompressed
    put32(s, nameCount); put32(s, nameOffset); put32(s, exportCount); put32(s, exportOffset);
    put32(s, k.importCount); put32(s, k.importOffset); put32(s, dependsOffset);
    put32(s, k.ieGuidsOffset); put32(s, k.importGuids); put32(s, k.exportGuids); put32(s, k.thumbnailOffset);
    s.insert(s.end(), k.guid.begin(), k.guid.end());
    put32(s, 1);
    for (uint32_t v : generation) put32(s, v);
    put32(s, k.engineVersion); put32(s, k.cookerVersion);
    put32(s, 0); put32(s, 0);  // no compression, no chunks
    append(s, k.raw, k.afterChunks, k.firstData);
    TM_CHECK(s.size() <= k.firstData, "summary grew");
    s.resize(k.firstData, 0);
    return s;
}

// ---- tagged properties ---------------------------------------------------------------------

struct Span {
    std::string name, type;
    size_t tag, value, end;
};

// Spans of a tagged property list starting at p; returns the position after "None".
size_t propSpans(const Package& k, const Bytes& d, size_t p, std::vector<Span>* spans) {
    for (;;) {
        const size_t tag = p;
        const std::string name = k.names.at(rdi(d, p));
        p += 8;
        if (name == "None") return p;
        const std::string type = k.names.at(rdi(d, p));
        p += 8;
        const int32_t size = rdi(d, p);
        p += 8;
        if (type == "StructProperty" || type == "ByteProperty") p += 8;
        else if (type == "BoolProperty") p += 1;
        TM_CHECK(size >= 0 && p + size <= d.size(), "bad property");
        if (spans) spans->push_back({name, type, tag, p, p + size});
        p += size;
    }
}

// The property list with one property's value replaced (its size field updated).
Bytes replaceValue(const Bytes& d, const Span& span, const Bytes& value) {
    Bytes out(d.begin(), d.begin() + span.value);
    set32(out, span.tag + 16, uint32_t(value.size()));
    out.insert(out.end(), value.begin(), value.end());
    out.insert(out.end(), d.begin() + span.end, d.end());
    return out;
}

// LODInfo (an array of one FSkeletalMeshLODInfo): per-section arrays grown to `sections`.
Bytes growLodInfo(const Package& k, const Bytes& value, size_t sections) {
    TM_CHECK(rdi(value, 0) == 1, "LODInfo is not one entry");
    Bytes element(value.begin() + 4, value.end());
    for (const char* name : {"TriangleSortSettings", "bEnableShadowCasting"}) {  // later property first
        std::vector<Span> spans;
        propSpans(k, element, 0, &spans);
        auto it = std::find_if(spans.begin(), spans.end(), [&](const Span& s) { return s.name == name; });
        TM_CHECK(it != spans.end(), "LODInfo field missing");
        const Bytes v(element.begin() + it->value, element.begin() + it->end);
        const int32_t n = rdi(v, 0);
        TM_CHECK(n >= 1 && size_t(n) <= sections, "LODInfo field size");
        Bytes grown;
        put32(grown, uint32_t(sections));
        if (std::string(name) == "bEnableShadowCasting") {
            append(grown, v, 4, v.size());
            for (size_t i = n; i < sections; ++i) grown.push_back(v[4]);
        } else {
            std::vector<std::pair<size_t, size_t>> items;
            size_t q = 4;
            for (int32_t i = 0; i < n; ++i) {
                const size_t start = q;
                q = propSpans(k, v, q, nullptr);
                items.push_back({start, q});
            }
            append(grown, v, 4, q);
            for (size_t i = n; i < sections; ++i) append(grown, v, items[0].first, items[0].second);
        }
        element = replaceValue(element, *it, grown);
    }
    Bytes out;
    put32(out, 1);
    out.insert(out.end(), element.begin(), element.end());
    return out;
}

// ---- skeletal meshes -----------------------------------------------------------------------

using Vec3 = std::array<double, 3>;
Vec3 operator-(const Vec3& a, const Vec3& b) { return {a[0] - b[0], a[1] - b[1], a[2] - b[2]}; }
Vec3 operator+(const Vec3& a, const Vec3& b) { return {a[0] + b[0], a[1] + b[1], a[2] + b[2]}; }
Vec3 operator*(const Vec3& a, double s) { return {a[0] * s, a[1] * s, a[2] * s}; }
double dot(const Vec3& a, const Vec3& b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
double length(const Vec3& a) { return std::sqrt(dot(a, a)); }

struct Vertex {
    std::array<uint8_t, 16> head{};  // packed tangent basis (8), bone indices (4), weights (4)
    Vec3 pos{};
    std::array<uint8_t, 4> uv{};    // half2
};
struct Section {
    uint16_t material = 0, chunk = 0;
    uint32_t firstIndex = 0, triangles = 0;
    uint8_t sort = 0;
};
struct Chunk {
    uint32_t firstVertex = 0;
    std::vector<uint16_t> boneMap;
    int32_t rigid = 0, soft = 0, maxInfluences = 0;
};
using Tri = std::array<uint32_t, 3>;

struct Mesh {
    Bytes d;
    size_t propsEnd = 0, materialsPos = 0, afterMaterials = 0, lodPos = 0;
    std::vector<int32_t> materials;
    std::vector<std::string> bones;
    std::vector<Section> sections;
    std::vector<uint32_t> indices;
    std::vector<uint16_t> activeBones;
    std::vector<Chunk> chunks;
    Bytes requiredBones;
    size_t vbHeader = 0, vbData = 0, afterVb = 0;
    bool packed = false;
    Vec3 extent{}, origin{};
    size_t stride = 32;
    std::vector<Vertex> verts;

    std::vector<Tri> sectionTris(size_t s) const {
        std::vector<Tri> out;
        const Section& sec = sections.at(s);
        for (uint32_t t = 0; t < sec.triangles; ++t) {
            const size_t i = sec.firstIndex + 3 * t;
            out.push_back({indices.at(i), indices.at(i + 1), indices.at(i + 2)});
        }
        return out;
    }
};

Mesh parseMesh(const Package& k, int32_t ref) {
    Mesh m;
    m.d = k.data(ref);
    const Bytes& d = m.d;
    size_t p = propSpans(k, d, 4, nullptr);
    m.propsEnd = p;
    p += 28;  // bounds
    m.materialsPos = p;
    const int32_t nm = rdi(d, p);
    p += 4;
    for (int32_t i = 0; i < nm; ++i, p += 4) m.materials.push_back(rdi(d, p));
    m.afterMaterials = p;
    p += 24;  // origin, rotation
    const int32_t nb = rdi(d, p);
    p += 4;
    for (int32_t i = 0; i < nb; ++i, p += 52) {
        const int32_t n = rdi(d, p), num = rdi(d, p + 4);
        m.bones.push_back(k.names.at(n) + (num ? "_" + std::to_string(num - 1) : ""));
    }
    p += 4;  // skeleton depth
    m.lodPos = p;
    TM_CHECK(rdi(d, p) == 1, "mesh has more than one LOD");
    const int32_t ns = rdi(d, p + 4);
    p += 8;
    for (int32_t i = 0; i < ns; ++i, p += 13) {
        Section s;
        s.material = rd16(d, p); s.chunk = rd16(d, p + 2);
        s.firstIndex = rd32(d, p + 4); s.triangles = rd32(d, p + 8); s.sort = d.at(p + 12);
        m.sections.push_back(s);
    }
    p += 5;  // CPU access flag, index size
    const int32_t es = rdi(d, p), ni = rdi(d, p + 4);
    TM_CHECK(es == 2 || es == 4, "index size");
    p += 8;
    for (int32_t i = 0; i < ni; ++i, p += es) m.indices.push_back(es == 2 ? rd16(d, p) : rd32(d, p));
    const int32_t na = rdi(d, p);
    p += 4;
    for (int32_t i = 0; i < na; ++i, p += 2) m.activeBones.push_back(rd16(d, p));
    const int32_t nc = rdi(d, p);
    p += 4;
    for (int32_t i = 0; i < nc; ++i) {
        Chunk c;
        c.firstVertex = rd32(d, p);
        TM_CHECK(rdi(d, p + 4) == 0 && rdi(d, p + 8) == 0, "chunk has CPU vertices");
        const int32_t n = rdi(d, p + 12);
        p += 16;
        for (int32_t j = 0; j < n; ++j, p += 2) c.boneMap.push_back(rd16(d, p));
        c.rigid = rdi(d, p); c.soft = rdi(d, p + 4); c.maxInfluences = rdi(d, p + 8);
        p += 12;
        m.chunks.push_back(c);
    }
    p += 8;  // size, vertex count
    const int32_t nr = rdi(d, p);
    p += 4;
    append(m.requiredBones, d, p, p + nr);
    p += nr;
    {  // raw point indices (bulk data)
        const uint32_t flags = rd32(d, p);
        const int32_t size = rdi(d, p + 8);
        p += 16;
        if (!(flags & 0x21) && size > 0) p += size;
    }
    m.vbHeader = p;  // the LOD's texcoord count, then the buffer's: texcoords, full UVs, packed, extent, origin, array
    p += 4;
    const uint32_t texcoords = rd32(d, p), fullUv = rd32(d, p + 4);
    m.packed = rd32(d, p + 8) != 0;
    for (int i = 0; i < 3; ++i) m.extent[i] = rdf(d, p + 12 + 4 * i), m.origin[i] = rdf(d, p + 24 + 4 * i);
    const int32_t stride = rdi(d, p + 36), nv = rdi(d, p + 40);
    TM_CHECK(texcoords == 1 && fullUv == 0 && stride == (m.packed ? 24 : 32),
             "vertex format of " + k.objName(ref) + ": " + std::to_string(texcoords) + " " + std::to_string(fullUv) + " " +
                 std::to_string(stride) + " at " + std::to_string(p));
    m.stride = size_t(stride);
    p += 44;
    m.vbData = p;
    for (int32_t i = 0; i < nv; ++i, p += stride) {
        Vertex v;
        std::memcpy(v.head.data(), &d.at(p), 16);
        if (m.packed) {
            const uint32_t w = rd32(d, p + 16);
            auto sx = [](uint32_t value, int bits) { return int32_t(value << (32 - bits)) >> (32 - bits); };
            v.pos = {sx(w & 0x7FF, 11) / 1023.0 * m.extent[0] + m.origin[0],
                     sx((w >> 11) & 0x7FF, 11) / 1023.0 * m.extent[1] + m.origin[1],
                     sx((w >> 22) & 0x3FF, 10) / 511.0 * m.extent[2] + m.origin[2]};
            std::memcpy(v.uv.data(), &d.at(p + 20), 4);
        } else {
            v.pos = {rdf(d, p + 16), rdf(d, p + 20), rdf(d, p + 24)};
            std::memcpy(v.uv.data(), &d.at(p + 28), 4);
        }
        m.verts.push_back(v);
    }
    m.afterVb = p;
    return m;
}

void putVertex(Bytes& out, const Mesh& format, const Vertex& v) {
    out.insert(out.end(), v.head.begin(), v.head.end());
    if (format.packed) {
        auto q = [](double value, double origin, double extent, int max) {
            const long r = std::lround((value - origin) / extent * max);
            return uint32_t(std::clamp<long>(r, -max, max));
        };
        const uint32_t x = q(v.pos[0], format.origin[0], format.extent[0], 1023) & 0x7FF;
        const uint32_t y = q(v.pos[1], format.origin[1], format.extent[1], 1023) & 0x7FF;
        const uint32_t z = q(v.pos[2], format.origin[2], format.extent[2], 511) & 0x3FF;
        put32(out, x | y << 11 | z << 22);
    } else {
        for (double c : v.pos) putf(out, float(c));
    }
    out.insert(out.end(), v.uv.begin(), v.uv.end());
}

// ---- geometry ------------------------------------------------------------------------------

// Vertices at the same position (UV seams split them) share a weld id.
std::vector<uint32_t> weld(const std::vector<Vertex>& verts) {
    std::map<std::array<long long, 3>, uint32_t> ids;
    std::vector<uint32_t> out(verts.size());
    for (size_t i = 0; i < verts.size(); ++i) {
        std::array<long long, 3> key;
        for (int c = 0; c < 3; ++c) key[c] = std::llround(verts[i].pos[c] / 1e-3);
        out[i] = ids.emplace(key, uint32_t(ids.size())).first->second;
    }
    return out;
}

struct Island {
    std::vector<size_t> tris;
    Vec3 lo{1e30, 1e30, 1e30}, hi{-1e30, -1e30, -1e30};
};

std::vector<Island> islands(const Mesh& m, const std::vector<Tri>& tris, const std::vector<uint32_t>& welded) {
    std::vector<uint32_t> parent(*std::max_element(welded.begin(), welded.end()) + 1);
    std::iota(parent.begin(), parent.end(), 0u);
    auto find = [&](uint32_t a) {
        while (parent[a] != a) a = parent[a] = parent[parent[a]];
        return a;
    };
    for (const Tri& t : tris) {
        parent[find(welded[t[0]])] = find(welded[t[1]]);
        parent[find(welded[t[1]])] = find(welded[t[2]]);
    }
    std::map<uint32_t, Island> groups;
    for (size_t i = 0; i < tris.size(); ++i) {
        Island& g = groups[find(welded[tris[i][0]])];
        g.tris.push_back(i);
        for (uint32_t v : tris[i])
            for (int c = 0; c < 3; ++c) {
                g.lo[c] = (std::min)(g.lo[c], m.verts[v].pos[c]);
                g.hi[c] = (std::max)(g.hi[c], m.verts[v].pos[c]);
            }
    }
    std::vector<Island> out;
    for (auto& [_, g] : groups) out.push_back(std::move(g));
    return out;
}

// Closest point on any of the segments a[i]-b[i].
std::pair<Vec3, double> closestOnSegments(const Vec3& point, const std::vector<Vec3>& a, const std::vector<Vec3>& b) {
    Vec3 best{};
    double bestDistance = 1e30;
    for (size_t i = 0; i < a.size(); ++i) {
        const Vec3 ab = b[i] - a[i];
        const double t = std::clamp(dot(point - a[i], ab) / (dot(ab, ab) + 1e-12), 0.0, 1.0);
        const Vec3 q = a[i] + ab * t;
        const double distance = length(point - q);
        if (distance < bestDistance) bestDistance = distance, best = q;
    }
    return {best, bestDistance};
}

// Edges used by one triangle only (in weld ids), as (vertex, vertex) pairs of representative indices.
std::vector<std::pair<uint32_t, uint32_t>> openEdges(const std::vector<Tri>& tris, const std::vector<uint32_t>& welded,
                                                     const std::vector<uint32_t>& representative) {
    std::map<std::pair<uint32_t, uint32_t>, int> count;
    for (const Tri& t : tris)
        for (int e = 0; e < 3; ++e) {
            uint32_t a = welded[t[e]], b = welded[t[(e + 1) % 3]];
            if (a > b) std::swap(a, b);
            ++count[{a, b}];
        }
    std::vector<std::pair<uint32_t, uint32_t>> out;
    for (const auto& [edge, n] : count)
        if (n == 1) out.push_back({representative[edge.first], representative[edge.second]});
    return out;
}

bool hasWord(const std::string& name, const char* word) { return name.find(word) != std::string::npos; }

struct Piece {
    size_t sourceChunk;            // bikini mesh chunk the vertices' bone indices refer to
    std::vector<Tri> tris;         // in bikini mesh vertex indices
    std::vector<Vec3> positions;   // per bikini mesh vertex (only the used ones matter)
    int32_t material;              // in the rebuilt package
};

// The shorts (uniform) and the two new pieces (from the bikini mesh), in the uniform's space.
struct Merge {
    std::set<std::pair<size_t, size_t>> removed;  // (section, triangle) of the uniform
    Piece body, bottoms;
};

Merge planMerge(const Package& uk, const Mesh& u, const Package& bk, const Mesh& b) {
    Merge plan;
    auto sectionsWith = [](const Package& k, const Mesh& m, const char* word) {
        std::vector<size_t> out;
        for (size_t s = 0; s < m.sections.size(); ++s)
            if (hasWord(k.objName(m.materials.at(m.sections[s].material)), word)) out.push_back(s);
        return out;
    };
    const std::vector<uint32_t> uw = weld(u.verts), bw = weld(b.verts);
    // The shorts: a cloth island between the waist and the thighs, wider than a belt loop.
    int found = 0;
    for (size_t s : sectionsWith(uk, u, "Cloth")) {
        const std::vector<Tri> tris = u.sectionTris(s);
        for (const Island& g : islands(u, tris, uw))
            if (g.lo[1] > -106 && g.hi[1] < -86 && g.hi[0] - g.lo[0] > 25 && g.tris.size() > 100) {
                ++found;
                for (size_t t : g.tris) plan.removed.insert({s, t});
            }
    }
    TM_CHECK(found == 1, "shorts not found");
    // The uniform's skin: sample points over it, and its open edges around the hips.
    std::vector<Tri> skin;
    for (size_t s : sectionsWith(uk, u, "Skin")) {
        const auto t = u.sectionTris(s);
        skin.insert(skin.end(), t.begin(), t.end());
    }
    TM_CHECK(!skin.empty(), "uniform skin not found");
    std::vector<Vec3> samples;
    constexpr int kSteps = 6;
    for (const Tri& t : skin)
        for (int i = 0; i <= kSteps; ++i)
            for (int j = 0; j <= kSteps - i; ++j) {
                const int l = kSteps - i - j;
                const Vec3 q = (u.verts[t[0]].pos * i + u.verts[t[1]].pos * j + u.verts[t[2]].pos * l) * (1.0 / kSteps);
                if (q[1] > -125 && q[1] < -65) samples.push_back(q);
            }
    std::vector<uint32_t> uRep(*std::max_element(uw.begin(), uw.end()) + 1, UINT32_MAX);
    for (size_t i = 0; i < uw.size(); ++i)
        if (uRep[uw[i]] == UINT32_MAX) uRep[uw[i]] = uint32_t(i);
    std::vector<Vec3> ea, eb;
    for (const auto& [x, y] : openEdges(skin, uw, uRep)) {
        const Vec3 &p = u.verts[x].pos, &q = u.verts[y].pos;
        if (p[1] > -110 && p[1] < -80 && q[1] > -110 && q[1] < -80 && std::fabs(p[0]) < 25 && std::fabs(q[0]) < 25)
            ea.push_back(p), eb.push_back(q);
    }
    TM_CHECK(ea.size() > 20, "uniform hip edges not found");
    // Bikini body triangles in the hip band that the uniform's skin does not cover.
    const std::vector<size_t> bodySections = sectionsWith(bk, b, "Cloth"), skinSections = sectionsWith(bk, b, "Skin");
    TM_CHECK(bodySections.size() == 1 && skinSections.size() == 1, "bikini sections");
    const std::vector<Tri> body = b.sectionTris(bodySections[0]);
    std::vector<Tri> patch;
    for (const Tri& t : body) {
        const Vec3 c = (b.verts[t[0]].pos + b.verts[t[1]].pos + b.verts[t[2]].pos) * (1.0 / 3);
        if (!(c[1] > -108 && c[1] < -84)) continue;
        double ds = 1e30;
        for (const Vec3& q : samples) ds = (std::min)(ds, dot(c - q, c - q));
        ds = std::sqrt(ds);
        const double db = closestOnSegments(c, ea, eb).second;
        if ((ds > 0.6 || db < ds + 0.25) && c[1] > -105) patch.push_back(t);
    }
    TM_CHECK(patch.size() > 50, "hip patch not found");
    // Pull the patch's open edge onto the uniform's edges (a hair inside), the rest follows.
    std::vector<uint32_t> bRep(*std::max_element(bw.begin(), bw.end()) + 1, UINT32_MAX);
    for (size_t i = 0; i < bw.size(); ++i)
        if (bRep[bw[i]] == UINT32_MAX) bRep[bw[i]] = uint32_t(i);
    std::set<uint32_t> boundary;
    for (const auto& [x, y] : openEdges(patch, bw, bRep)) boundary.insert(bw[x]), boundary.insert(bw[y]);
    std::vector<Vec3> sources, displacements;
    std::map<uint32_t, Vec3> snapped;  // weld id -> position
    for (uint32_t w : boundary) {
        const Vec3 p = b.verts[bRep[w]].pos;
        const auto [q, distance] = closestOnSegments(p, ea, eb);
        if (distance >= 3.0) continue;
        Vec3 inward{-q[0], 0.0, -1.0 - q[2]};
        inward = inward * (1.0 / (length(inward) + 1e-9));
        const Vec3 target = q + inward * 0.15;
        sources.push_back(p);
        displacements.push_back(target - p);
        snapped[w] = target;
    }
    auto field = [&](const Vec3& p) {
        Vec3 sum{};
        double weights = 0, nearest = 1e30;
        for (size_t i = 0; i < sources.size(); ++i) {
            const double dd = length(p - sources[i]);
            const double w = std::exp(-(dd / 4.0) * (dd / 4.0)) / (dd + 0.05);
            sum = sum + displacements[i] * w;
            weights += w;
            nearest = (std::min)(nearest, dd);
        }
        if (sources.empty()) return Vec3{};
        const double blend = std::clamp(std::exp(-(nearest / 4.0) * (nearest / 4.0)), 0.0, 1.0);
        return sum * (1.0 / (std::max)(weights, 1e-9)) * blend;
    };
    plan.body.sourceChunk = b.sections[bodySections[0]].chunk;
    plan.body.tris = patch;
    plan.body.positions.resize(b.verts.size());
    for (const Tri& t : patch)
        for (uint32_t v : t) {
            auto it = snapped.find(bw[v]);
            plan.body.positions[v] = it != snapped.end() ? it->second : b.verts[v].pos + field(b.verts[v].pos);
        }
    // The bikini bottoms: the bikini's skin-material pieces below the waist.
    const std::vector<Tri> bikiniSkin = b.sectionTris(skinSections[0]);
    plan.bottoms.sourceChunk = b.sections[skinSections[0]].chunk;
    for (const Island& g : islands(b, bikiniSkin, bw))
        if (g.lo[1] > -110)
            for (size_t t : g.tris) plan.bottoms.tris.push_back(bikiniSkin[t]);
    TM_CHECK(plan.bottoms.tris.size() > 500, "bikini bottoms not found");
    plan.bottoms.positions.resize(b.verts.size());
    for (const Tri& t : plan.bottoms.tris)
        for (uint32_t v : t) plan.bottoms.positions[v] = b.verts[v].pos + field(b.verts[v].pos);
    return plan;
}

// The uniform mesh's export data with the plan applied; rawPointsAt receives the position of
// the raw point indices' bulk header (its file offset is patched once the export is placed).
Bytes rebuildMesh(const Package& uk, const Mesh& u, const Mesh& b, const Merge& plan, size_t& rawPointsAt) {
    // Bone maps: the bikini's chunk bone indices, renamed to the uniform's skeleton.
    std::map<std::string, uint16_t> boneIndex;
    for (size_t i = 0; i < u.bones.size(); ++i) boneIndex.emplace(u.bones[i], uint16_t(i));
    auto mapBones = [&](const std::vector<uint16_t>& map) {
        std::vector<uint16_t> out;
        for (uint16_t bone : map) {
            auto it = boneIndex.find(b.bones.at(bone));
            TM_CHECK(it != boneIndex.end(), "bikini bone missing from the uniform");
            out.push_back(it->second);
        }
        return out;
    };
    std::vector<Vertex> verts = u.verts;
    std::vector<Section> sections;
    std::vector<uint32_t> indices;
    for (size_t s = 0; s < u.sections.size(); ++s) {
        Section sec = u.sections[s];
        sec.firstIndex = uint32_t(indices.size());
        const auto tris = u.sectionTris(s);
        sec.triangles = 0;
        for (size_t t = 0; t < tris.size(); ++t) {
            if (plan.removed.count({s, t})) continue;
            indices.insert(indices.end(), tris[t].begin(), tris[t].end());
            ++sec.triangles;
        }
        sections.push_back(sec);
    }
    std::vector<Chunk> chunks = u.chunks;
    std::set<uint16_t> active(u.activeBones.begin(), u.activeBones.end());
    // Material slots: the bottoms' material is appended first, then the hip skin's.
    const std::pair<const Piece*, uint16_t> pieces[] = {{&plan.body, uint16_t(u.materials.size() + 1)},
                                                        {&plan.bottoms, uint16_t(u.materials.size())}};
    for (const auto& [piece, slot] : pieces) {
        Chunk chunk;
        chunk.firstVertex = uint32_t(verts.size());
        chunk.boneMap = mapBones(b.chunks.at(piece->sourceChunk).boneMap);
        active.insert(chunk.boneMap.begin(), chunk.boneMap.end());
        std::map<uint32_t, uint32_t> remap;
        Section sec;
        sec.material = slot;
        sec.chunk = uint16_t(chunks.size());
        sec.firstIndex = uint32_t(indices.size());
        for (const Tri& t : piece->tris)
            for (uint32_t v : t) {
                auto [it, added] = remap.emplace(v, uint32_t(verts.size()));
                if (added) {
                    Vertex nv = b.verts[v];
                    nv.pos = piece->positions[v];
                    verts.push_back(nv);
                }
                indices.push_back(it->second);
            }
        sec.triangles = uint32_t(piece->tris.size());
        chunk.rigid = 0;
        chunk.soft = int32_t(remap.size());
        chunk.maxInfluences = 4;
        chunks.push_back(chunk);
        sections.push_back(sec);
    }
    TM_CHECK(verts.size() < 65536, "too many vertices for 16-bit indices");

    const Bytes& d = u.d;
    std::vector<Span> spans;
    propSpans(uk, d, 4, &spans);
    auto lod = std::find_if(spans.begin(), spans.end(), [](const Span& s) { return s.name == "LODInfo"; });
    TM_CHECK(lod != spans.end(), "LODInfo missing");
    const Bytes props(d.begin(), d.begin() + u.propsEnd);
    Bytes out = replaceValue(props, *lod, growLodInfo(uk, Bytes(d.begin() + lod->value, d.begin() + lod->end), sections.size()));
    append(out, d, u.propsEnd, u.materialsPos);
    put32(out, uint32_t(u.materials.size() + 2));
    for (int32_t m : u.materials) put32(out, m);
    put32(out, plan.bottoms.material);
    put32(out, plan.body.material);
    append(out, d, u.afterMaterials, u.lodPos);
    put32(out, 1);
    put32(out, uint32_t(sections.size()));
    for (const Section& s : sections) {
        put16(out, s.material); put16(out, s.chunk); put32(out, s.firstIndex); put32(out, s.triangles);
        out.push_back(s.sort);
    }
    const size_t flagsAt = u.lodPos + 8 + 13 * u.sections.size();
    append(out, d, flagsAt, flagsAt + 5);
    put32(out, 2);
    put32(out, uint32_t(indices.size()));
    for (uint32_t i : indices) put16(out, uint16_t(i));
    put32(out, uint32_t(active.size()));
    for (uint16_t a : active) put16(out, a);
    put32(out, uint32_t(chunks.size()));
    for (const Chunk& c : chunks) {
        put32(out, c.firstVertex); put32(out, 0); put32(out, 0);
        put32(out, uint32_t(c.boneMap.size()));
        for (uint16_t bone : c.boneMap) put16(out, bone);
        put32(out, c.rigid); put32(out, c.soft); put32(out, c.maxInfluences);
    }
    put32(out, 0);
    put32(out, uint32_t(verts.size()));
    put32(out, uint32_t(u.requiredBones.size()));
    out.insert(out.end(), u.requiredBones.begin(), u.requiredBones.end());
    rawPointsAt = out.size();
    put32(out, 0); put32(out, 0); put32(out, 0); put32(out, 0);
    append(out, d, u.vbHeader, u.vbData - 4);
    put32(out, uint32_t(verts.size()));
    for (const Vertex& v : verts) putVertex(out, u, v);
    append(out, d, u.afterVb, d.size());
    return out;
}

// ---- copying objects between packages ------------------------------------------------------

struct Copier {
    const Package& dst;
    const Package& src;
    std::vector<std::string> names;
    std::vector<uint64_t> nameFlags;
    std::vector<Export> exports;
    std::unordered_map<std::string, int32_t> nameIndex;
    std::map<int32_t, int32_t> objects{{0, 0}};
    std::map<std::pair<std::string, std::string>, int32_t> dstPaths;
    std::vector<std::pair<size_t, int32_t>> appended;  // (export slot, source export)

    Copier(const Package& d, const Package& s) : dst(d), src(s), names(d.names), nameFlags(d.nameFlags), exports(d.exports) {
        for (size_t i = 0; i < names.size(); ++i) nameIndex.emplace(names[i], int32_t(i));
        for (size_t i = 0; i < dst.exports.size(); ++i) dstPaths[{dst.path(int32_t(i + 1)), dst.className(int32_t(i + 1))}] = int32_t(i + 1);
        for (size_t i = 0; i < dst.imports.size(); ++i)
            dstPaths.emplace(std::make_pair(dst.path(-int32_t(i) - 1), dst.className(-int32_t(i) - 1)), -int32_t(i) - 1);
    }

    int32_t name(int32_t srcIndex) {
        const std::string& n = src.names.at(srcIndex);
        auto [it, added] = nameIndex.emplace(n, int32_t(names.size()));
        if (added) names.push_back(n), nameFlags.push_back(src.nameFlags.at(srcIndex));
        return it->second;
    }

    int32_t object(int32_t ref) {
        if (auto it = objects.find(ref); it != objects.end()) return it->second;
        const auto key = std::make_pair(src.path(ref), src.className(ref));
        if (auto it = dstPaths.find(key); it != dstPaths.end()) return objects[ref] = it->second;
        TM_CHECK(ref > 0, "import missing from the uniform package: " + key.first);
        const Export& se = src.exports.at(ref - 1);
        exports.push_back(se);
        const int32_t index = int32_t(exports.size());
        objects[ref] = index;
        dstPaths[key] = index;
        const int32_t n = name(se.name), cls = object(se.cls), super = object(se.super), outer = object(se.outer),
                      archetype = object(se.archetype);
        Export& e = exports[index - 1];
        e.name = n, e.cls = cls, e.super = super, e.outer = outer, e.archetype = archetype;
        appended.push_back({size_t(index - 1), ref});
        return index;
    }

    size_t fname(const Bytes& d, size_t p, Bytes& out) {
        put32(out, uint32_t(name(rdi(d, p))));
        put32(out, rd32(d, p + 4));
        return p + 8;
    }

    size_t props(const Bytes& d, size_t p, Bytes& out) {
        static const std::set<std::string> rawStructs = {"Guid", "Vector", "Rotator", "Color", "LinearColor", "Vector2D",
                                                         "Box", "Matrix", "Plane", "Quat", "Vector4", "IntPoint",
                                                         "BoxSphereBounds", "TwoVectors"};
        static const std::set<std::string> structArrays = {"ScalarParameterValues", "TextureParameterValues", "VectorParameterValues"};
        for (;;) {
            const std::string pname = src.names.at(rdi(d, p));
            p = fname(d, p, out);
            if (pname == "None") return p;
            const std::string type = src.names.at(rdi(d, p));
            p = fname(d, p, out);
            const int32_t size = rdi(d, p);
            append(out, d, p, p + 8);
            p += 8;
            if (type == "StructProperty") {
                const std::string sname = src.names.at(rdi(d, p));
                p = fname(d, p, out);
                const size_t end = p + size;
                if (rawStructs.count(sname)) append(out, d, p, end);
                else TM_CHECK(props(d, p, out) == end, "struct size");
                p = end;
                continue;
            }
            if (type == "BoolProperty") {
                out.push_back(d.at(p++));
                continue;
            }
            if (type == "ByteProperty") {
                p = fname(d, p, out);
                if (size == 8) fname(d, p, out);
                else append(out, d, p, p + size);
                p += size;
                continue;
            }
            const size_t end = p + size;
            if (type == "NameProperty") {
                fname(d, p, out);
            } else if (type == "ObjectProperty" || type == "ClassProperty" || type == "ComponentProperty") {
                put32(out, uint32_t(object(rdi(d, p))));
            } else if (type == "ArrayProperty") {
                const int32_t count = rdi(d, p);
                append(out, d, p, p + 4);
                if (structArrays.count(pname)) {
                    size_t q = p + 4;
                    for (int32_t i = 0; i < count; ++i) q = props(d, q, out);
                    TM_CHECK(q == end, "array size");
                } else {
                    TM_CHECK(pname == "ReferencedTextureGuids", "unknown array " + pname);
                    append(out, d, p + 4, end);
                }
            } else {
                TM_CHECK(type == "IntProperty" || type == "FloatProperty" || type == "StrProperty", "property type " + type);
                append(out, d, p, end);
            }
            p = end;
        }
    }

    size_t bulk(const Bytes& d, size_t p, Bytes& out, size_t srcBase, size_t dstBase) {
        const uint32_t flags = rd32(d, p);
        const int32_t count = rdi(d, p + 4), size = rdi(d, p + 8);
        uint32_t offset = rd32(d, p + 12);
        const bool inline_ = !(flags & 0x21) && size > 0;
        if (inline_) {
            TM_CHECK(offset == srcBase + p + 16, "bulk data offset");
            offset = uint32_t(dstBase + out.size() + 16);
        }
        put32(out, flags); put32(out, count); put32(out, size); put32(out, offset);
        p += 16;
        if (inline_) append(out, d, p, p + size), p += size;
        return p;
    }

    Bytes exportData(int32_t ref, size_t dstOffset) {
        const Export& se = src.exports.at(ref - 1);
        const Bytes d = src.data(ref);
        const std::string cls = src.className(ref);
        Bytes out(d.begin(), d.begin() + 4);
        size_t p = props(d, 4, out);
        if (cls == "Texture2D") {
            p = bulk(d, p, out, se.offset, dstOffset);
            const int32_t mips = rdi(d, p);
            append(out, d, p, p + 4);
            p += 4;
            for (int32_t i = 0; i < mips; ++i) {
                p = bulk(d, p, out, se.offset, dstOffset);
                append(out, d, p, p + 8);
                p += 8;
            }
            append(out, d, p, d.size());  // cache guid
        } else if (cls == "MaterialInstanceConstant") {
            // FMaterial: compile errors, texture dependency map (both empty), max dependency
            // length, id, user texcoords, uniform expression textures, flags, texture lookups,
            // dropped fallback components, guid, static switch parameters, the rest empty.
            TM_CHECK(rdi(d, p) == 0 && rdi(d, p + 4) == 0, "material resource");
            append(out, d, p, p + 32);
            p += 32;
            const int32_t textures = rdi(d, p);
            append(out, d, p, p + 4);
            p += 4;
            for (int32_t i = 0; i < textures; ++i, p += 4) put32(out, uint32_t(object(rdi(d, p))));
            const size_t flags = p;
            p += 24;
            p += 4 + 16 * size_t(rdi(d, p));
            p += 20;
            append(out, d, flags, p);
            const int32_t switches = rdi(d, p);
            append(out, d, p, p + 4);
            p += 4;
            for (int32_t i = 0; i < switches; ++i) {
                p = fname(d, p, out);
                append(out, d, p, p + 24);
                p += 24;
            }
            for (size_t i = p; i < d.size(); ++i) TM_CHECK(d[i] == 0, "material resource tail");
            append(out, d, p, d.size());
        } else {
            TM_CHECK(cls == "Package", "cannot copy a " + cls);
            append(out, d, p, d.size());
        }
        return out;
    }
};

// ---- building --------------------------------------------------------------------------------

struct Output {
    Bytes modded, plain;
};

Output build(const Bytes& uniformFile, const Bytes& bikiniFile) {
    const Package uk = parsePackage(uniformFile), bk = parsePackage(bikiniFile);
    Copier copier(uk, bk);
    struct Job {
        const char *uniform, *bikini, *skin, *body;
    };
    const Job jobs[] = {
        {"SK_CH_Main_Juliet", "SK_CH_Main_Juliet_Cos22", "MI_CH_Main_Juliet_Skin_Cos22", "MI_CH_Main_Juliet_Cloth_Cos22"},
        {"SK_CH_Main_Juliet_Cine", "SK_CH_Main_Juliet_Cine_Cos22", "MI_CH_Main_Juliet_Skin_Cine_Cos22",
         "MI_CH_Main_Juliet_Cloth_Cine_Cos22"},
    };
    struct Rebuilt {
        int32_t ref;
        Bytes data;
        size_t rawPointsAt;
    };
    std::vector<Rebuilt> meshes;
    for (const Job& job : jobs) {
        const int32_t uref = uk.find(job.uniform, "SkeletalMesh"), bref = bk.find(job.bikini, "SkeletalMesh");
        const int32_t skin = bk.find(job.skin, "MaterialInstanceConstant"), body = bk.find(job.body, "MaterialInstanceConstant");
        TM_CHECK(uref && bref && skin && body, std::string("objects of ") + job.uniform);
        const Mesh u = parseMesh(uk, uref), b = parseMesh(bk, bref);
        Merge plan = planMerge(uk, u, bk, b);
        plan.bottoms.material = copier.object(skin);
        plan.body.material = copier.object(body);
        size_t rawPointsAt = 0;
        Bytes data = rebuildMesh(uk, u, b, plan, rawPointsAt);
        logf("[thong] %s: shorts %zu triangles out, hip skin %zu and bikini bottoms %zu in", job.uniform,
             plan.removed.size(), plan.body.tris.size(), plan.bottoms.tris.size());
        meshes.push_back({uref, std::move(data), rawPointsAt});
    }
    // Layout: the original image, copied objects, rebuilt meshes, then the tables.
    Output result;
    Bytes& img = result.modded;
    img = uk.d;
    // Copying an object can add more (a material's textures): the list grows while it is written.
    for (size_t i = 0; i < copier.appended.size(); ++i) {
        const auto [slot, ref] = copier.appended[i];
        const Bytes data = copier.exportData(ref, img.size());
        copier.exports[slot].offset = int32_t(img.size());
        copier.exports[slot].size = int32_t(data.size());
        img.insert(img.end(), data.begin(), data.end());
    }
    for (Rebuilt& mesh : meshes) {
        set32(mesh.data, mesh.rawPointsAt + 12, uint32_t(img.size() + mesh.rawPointsAt + 16));
        copier.exports[mesh.ref - 1].offset = int32_t(img.size());
        copier.exports[mesh.ref - 1].size = int32_t(mesh.data.size());
        img.insert(img.end(), mesh.data.begin(), mesh.data.end());
    }
    const uint32_t nameOffset = uint32_t(img.size());
    for (size_t i = 0; i < copier.names.size(); ++i) putName(img, copier.names[i], copier.nameFlags[i]);
    const uint32_t exportOffset = uint32_t(img.size());
    for (const Export& e : copier.exports) putExport(img, e);
    const uint32_t dependsOffset = uint32_t(img.size());
    img.resize(img.size() + 4 * copier.exports.size(), 0);
    const Bytes head = summary(uk, uint32_t(copier.names.size()), nameOffset, uint32_t(copier.exports.size()), exportOffset,
                               dependsOffset,
                               {uint32_t(copier.exports.size()), uint32_t(copier.names.size()), uk.generations.at(0)[2]});
    std::copy(head.begin(), head.end(), img.begin());
    // The original, uncompressed, padded to the same size (the file tables give one size).
    result.plain = uk.d;
    const Bytes plainHead = summary(uk, uk.nameCount, uk.nameOffset, uk.exportCount, uk.exportOffset, uk.dependsOffset,
                                    uk.generations.at(0));
    std::copy(plainHead.begin(), plainHead.end(), result.plain.begin());
    TM_CHECK(result.plain.size() <= img.size(), "plain copy larger");
    result.plain.resize(img.size(), 0);
    return result;
}

// "<size> 0 ..\AshGame\CookedXbox360\costume00.xxx 0" with the new size; false if absent.
bool patchToc(std::string& toc, size_t size) {
    const std::string needle = "\\AshGame\\CookedXbox360\\costume00.xxx ";
    size_t at = 0;
    bool patched = false;
    while ((at = toc.find(needle, at)) != std::string::npos) {
        const size_t lineStart = toc.rfind('\n', at) == std::string::npos ? 0 : toc.rfind('\n', at) + 1;
        const size_t space = toc.find(' ', lineStart);
        if (space == std::string::npos || space > at) return false;
        toc.replace(lineStart, space - lineStart, std::to_string(size));
        patched = true;
        at = lineStart + needle.size();
    }
    return patched;
}

std::mutex g_mutex;
std::filesystem::path g_modded, g_plain;
int g_served = -1;  // 1 modded, 0 plain

bool writeFile(const std::filesystem::path& path, const void* data, size_t size) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(static_cast<const char*>(data), std::streamsize(size));
    return bool(out);
}

}  // namespace

void prepare(std::shared_ptr<DiscImage> disc, const std::filesystem::path& folder) {
    auto read = [&](const std::string& path, Bytes& data) {
        if (disc) return disc->readFile(path, data);
        std::ifstream in(folder / std::filesystem::u8path(path), std::ios::binary);
        if (!in) return false;
        data.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        return true;
    };
    std::vector<std::string> tocs;
    if (disc) {
        for (const DiscImage::Entry* e : disc->list("AshGame"))
            if (!e->directory && e->name.rfind("Xbox360TOC", 0) == 0) tocs.push_back("AshGame/" + e->name);
    } else {
        std::error_code error;
        for (const auto& entry : std::filesystem::directory_iterator(folder / "AshGame", error))
            if (entry.path().filename().string().rfind("Xbox360TOC", 0) == 0) tocs.push_back("AshGame/" + entry.path().filename().string());
    }
    Bytes uniform, bikini;
    if (!read(kUniformPath, uniform) || !read(kBikiniPath, bikini) || tocs.empty()) {
        logf("[thong] the outfit packages or file tables are missing: Thong Mode is unavailable");
        return;
    }
    const std::filesystem::path dir = userDirectory() / "cache" / "thong_mode";
    std::error_code error;
    std::filesystem::create_directories(dir, error);
    const std::filesystem::path modded = dir / "costume00_thong.xxx", plain = dir / "costume00_original.xxx",
                                stamp = dir / "stamp.txt";
    std::string key = std::string(kVersion) + " " + std::to_string(uniform.size()) + " " + std::to_string(bikini.size());
    std::vector<std::pair<std::string, std::string>> tocFiles;  // disc path, patched text
    std::string current;
    {
        std::ifstream in(stamp);
        std::getline(in, current);
    }
    size_t size = 0;
    const bool cached = current == key && std::filesystem::exists(modded) && std::filesystem::exists(plain);
    if (cached) {
        size = size_t(std::filesystem::file_size(modded, error));
    } else {
        try {
            const auto start = std::chrono::steady_clock::now();
            const Output output = build(uniform, bikini);
            size = output.modded.size();
            if (!writeFile(modded, output.modded.data(), size) || !writeFile(plain, output.plain.data(), output.plain.size())) {
                logf("[thong] cannot write %s", dir.u8string().c_str());
                return;
            }
            writeFile(stamp, key.data(), key.size());
            logf("[thong] built the outfit (%zu bytes) in %lld ms", size,
                 (long long)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count());
        } catch (const std::exception& e) {
            logf("[thong] cannot build the outfit (%s): Thong Mode is unavailable", e.what());
            return;
        }
    }
    for (const std::string& toc : tocs) {
        Bytes data;
        if (!read(toc, data)) continue;
        std::string text(data.begin(), data.end());
        if (!patchToc(text, size)) continue;
        const std::filesystem::path out = dir / std::filesystem::u8path(toc.substr(toc.rfind('/') + 1));
        if (!writeFile(out, text.data(), text.size())) continue;
        setFileOverride(toc, out);
    }
    {
        std::lock_guard lock(g_mutex);
        g_modded = modded;
        g_plain = plain;
        g_served = -1;
    }
    refresh();
}

void refresh() {
    std::lock_guard lock(g_mutex);
    if (g_modded.empty()) return;
    const int want = host::settings().thongMode ? 1 : 0;
    if (want == g_served) return;
    g_served = want;
    setFileOverride(kUniformPath, want ? g_modded : g_plain);
    logf("[thong] Thong Mode %s", want ? "on" : "off");
}

}  // namespace lc::thong_mode
