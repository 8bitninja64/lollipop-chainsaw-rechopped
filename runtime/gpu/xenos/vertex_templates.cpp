// Vertex shader templates (vertex_templates.h).
#include "vertex_templates.h"

#include "translator.h"

#include <algorithm>
#include <map>
#include <set>
#include <tuple>

namespace lc::xenos {
namespace {

// The ALU no-op the game writes over exports the pixel shader does not read.
bool isNop(const uint32_t* w) { return w[0] == 0xC8000000u && w[1] == 0 && w[2] == 0x02000000u; }
// An ALU export to interpolator 0-15 (export_data set, vector destination below 16).
bool isInterpolatorExport(const uint32_t* w) { return ((w[0] >> 15) & 1) && (w[0] & 0x3F) < 16; }

// The fields of a vertex fetch the patching keeps: opcode, registers, source component,
// predication and which destination components are kept (swizzle 6/7).
uint64_t fetchIdentity(const uint32_t* w) {
    uint32_t kept = 0;
    for (int i = 0; i < 4; ++i)
        if (((w[1] >> (i * 3)) & 7) >= 6) kept |= 1u << i;
    return (uint64_t(w[0] & 0xC00FFFFFu) << 32) | (w[1] & 0x80000000u) | (w[2] >> 31) << 30 | kept;
}

// Where each component of a vertex format lies (the translator's emitVertexFetch decodes
// the same formats): dword | shift << 2 | width << 7 | kind << 13 (0 integer, 1 half,
// 2 float); width 0 = absent. False for formats the translator does not support.
bool componentLayout(uint32_t format, uint32_t (&layout)[4]) {
    auto at = [](uint32_t dword, uint32_t shift, uint32_t width, uint32_t kind = 0) {
        return dword | shift << 2 | width << 7 | kind << 13;
    };
    layout[0] = layout[1] = layout[2] = layout[3] = 0;
    switch (format) {
    case 6: for (uint32_t c = 0; c < 4; ++c) layout[c] = at(0, c * 8, 8); return true;  // 8_8_8_8
    case 7: layout[0] = at(0, 0, 10); layout[1] = at(0, 10, 10); layout[2] = at(0, 20, 10); layout[3] = at(0, 30, 2); return true;
    case 16: layout[0] = at(0, 0, 11); layout[1] = at(0, 11, 11); layout[2] = at(0, 22, 10); return true;  // 10_11_11
    case 17: layout[0] = at(0, 0, 10); layout[1] = at(0, 10, 11); layout[2] = at(0, 21, 11); return true;  // 11_11_10
    case 25: layout[0] = at(0, 0, 16); layout[1] = at(0, 16, 16); return true;  // 16_16
    case 26: for (uint32_t c = 0; c < 4; ++c) layout[c] = at(c / 2, (c & 1) * 16, 16); return true;
    case 31: layout[0] = at(0, 0, 16, 1); layout[1] = at(0, 16, 16, 1); return true;  // 16_16_FLOAT
    case 32: for (uint32_t c = 0; c < 4; ++c) layout[c] = at(c / 2, (c & 1) * 16, 16, 1); return true;
    case 33: case 34: case 35: {  // 32, 32_32, 32_32_32_32 integer
        const uint32_t count = format == 35 ? 4 : format - 32;
        for (uint32_t c = 0; c < count; ++c) layout[c] = at(c, 0, 32);
        return true;
    }
    case 36: case 37: case 38: case 57: {  // 32_FLOAT .. 32_32_32_32_FLOAT, 57 32_32_32_FLOAT
        const uint32_t count = format == 57 ? 3 : format == 38 ? 4 : format - 35;
        for (uint32_t c = 0; c < count; ++c) layout[c] = at(c, 0, 32, 2);
        return true;
    }
    default: return false;
    }
}

struct Layout {
    Program program;
    uint32_t controlSlots = 0;          // slots holding control flow
    std::set<uint32_t> fetchSlots;      // every fetch
    std::vector<uint32_t> vertexSlots;  // vertex fetches, ascending
    std::vector<std::vector<uint32_t>> clauses;  // vertex fetches by exec, in program order
};

Layout layout(const std::vector<uint32_t>& words) {
    Layout result;
    result.program = decode(ShaderType::Vertex, words);
    result.controlSlots = uint32_t((result.program.controlFlow.size() + 1) / 2);
    for (const auto& cf : result.program.controlFlow) {
        if (!cf.isExec()) continue;
        std::vector<uint32_t> clause;
        for (uint32_t n = 0; n < cf.execCount(); ++n) {
            const uint32_t slot = cf.execAddress() + n;
            if (!cf.isFetch(n) || slot >= result.program.slotCount()) continue;
            result.fetchSlots.insert(slot);
            if (result.program.fetch(slot).opcode() == FetchOpcode::VertexFetch) clause.push_back(slot);
        }
        if (!clause.empty()) result.clauses.push_back(std::move(clause));
    }
    result.vertexSlots = vertexFetchSlots(result.program);
    return result;
}

}  // namespace

uint64_t templateKey(const std::vector<uint32_t>& words) {
    const Layout l = layout(words);
    uint64_t hash = 1469598103934665603ull;
    auto mix = [&](uint64_t value) { hash = (hash ^ value) * 1099511628211ull; };
    mix(words.size());
    for (uint32_t i = 0; i < l.controlSlots * 3 && i < words.size(); ++i) mix(words[i]);
    for (const uint32_t slot : l.vertexSlots) mix(slot);
    for (uint32_t slot = l.controlSlots; slot < l.program.slotCount(); ++slot) {
        const uint32_t* w = words.data() + slot * 3;
        if (l.fetchSlots.count(slot)) {
            if (l.program.fetch(slot).opcode() == FetchOpcode::VertexFetch) continue;
        } else if (isNop(w) || isInterpolatorExport(w)) {
            continue;
        }
        mix(slot);
        mix(w[0]);
        mix(w[1]);
        mix(w[2]);
    }
    return hash;
}

bool deriveTemplateConstants(const std::vector<uint32_t>& templ, const std::vector<uint32_t>& patched,
                             const std::vector<uint32_t>& fetchConstants, TemplateConstants& constants) {
    constants = {};
    if (templ.size() != patched.size() || templ.size() % 3) return false;
    const Layout t = layout(templ), p = layout(patched);
    if (t.controlSlots != p.controlSlots || t.fetchSlots != p.fetchSlots || t.vertexSlots != p.vertexSlots ||
        t.clauses != p.clauses || t.vertexSlots.size() > 32)
        return false;
    if (!std::equal(templ.begin(), templ.begin() + t.controlSlots * 3, patched.begin())) return false;

    // ALU and other fetches: equal, or an interpolator export renumbered or blanked.
    int templateFor[16], patchedFor[16];
    std::fill(std::begin(templateFor), std::end(templateFor), -1);
    std::fill(std::begin(patchedFor), std::end(patchedFor), -1);
    for (uint32_t slot = t.controlSlots; slot < t.program.slotCount(); ++slot) {
        const uint32_t* a = templ.data() + slot * 3;
        const uint32_t* b = patched.data() + slot * 3;
        if (t.fetchSlots.count(slot)) {
            if (t.program.fetch(slot).opcode() == FetchOpcode::VertexFetch) continue;
            if (!std::equal(a, a + 3, b)) return false;
            continue;
        }
        if (std::equal(a, a + 3, b)) continue;
        if (!isInterpolatorExport(a)) return false;
        if (isNop(b)) continue;
        if (!isInterpolatorExport(b) || (a[0] & ~0x3Fu) != (b[0] & ~0x3Fu) || a[1] != b[1] || a[2] != b[2]) return false;
        const int from = int(a[0] & 0x3F), to = int(b[0] & 0x3F);
        if ((templateFor[to] >= 0 && templateFor[to] != from) || (patchedFor[from] >= 0 && patchedFor[from] != to))
            return false;
        templateFor[to] = from;
        patchedFor[from] = to;
    }
    // Exports the patching left in place map to themselves.
    for (uint32_t slot = t.controlSlots; slot < t.program.slotCount(); ++slot) {
        const uint32_t* a = templ.data() + slot * 3;
        const uint32_t* b = patched.data() + slot * 3;
        if (t.fetchSlots.count(slot) || !std::equal(a, a + 3, b) || !isInterpolatorExport(a)) continue;
        const int reg = int(a[0] & 0x3F);
        if ((templateFor[reg] >= 0 && templateFor[reg] != reg) || (patchedFor[reg] >= 0 && patchedFor[reg] != reg))
            return false;
        templateFor[reg] = reg;
        patchedFor[reg] = reg;
    }
    for (int i = 0; i < 16; ++i) constants.outputMap[i] = templateFor[i] >= 0 ? uint32_t(templateFor[i]) : 16u;

    // Vertex fetches: per clause, pair template and patched fetches by what the patching keeps.
    std::map<uint32_t, uint32_t> patchedSlotFor;  // template slot -> patched slot
    for (const auto& clause : t.clauses) {
        std::map<uint64_t, uint32_t> byIdentity;
        for (const uint32_t slot : clause)
            if (!byIdentity.emplace(fetchIdentity(patched.data() + slot * 3), slot).second) return false;
        std::set<uint64_t> used;
        for (const uint32_t slot : clause) {
            const uint64_t identity = fetchIdentity(templ.data() + slot * 3);
            const auto found = byIdentity.find(identity);
            if (found == byIdentity.end() || !used.insert(identity).second) return false;
            patchedSlotFor[slot] = found->second;
        }
    }
    // Effective constant and stride of each patched fetch, in translation order (mini
    // fetches reuse the previous full fetch's).
    std::map<uint32_t, std::pair<uint32_t, uint32_t>> source;  // patched slot -> constant, stride
    uint32_t lastConstant = 0, lastStride = 0;
    for (const auto& clause : p.clauses) {
        for (const uint32_t slot : clause) {
            const FetchInstruction fetch = p.program.fetch(slot);
            if (!fetch.isMiniFetch()) {
                lastConstant = fetch.vertexConstant();
                lastStride = fetch.vertexStride();
            }
            source[slot] = {lastConstant, lastStride};
        }
    }
    for (size_t k = 0; k < t.vertexSlots.size(); ++k) {
        const uint32_t slot = patchedSlotFor.at(t.vertexSlots[k]);
        const FetchInstruction fetch = p.program.fetch(slot);
        if (!componentLayout(fetch.vertexFormat(), constants.layout[k])) return false;
        const auto [constant, stride] = source.at(slot);
        const auto binding = std::find(fetchConstants.begin(), fetchConstants.end(), constant);
        if (binding == fetchConstants.end()) return false;
        constants.fetch[k][0] = uint32_t(binding - fetchConstants.begin());
        constants.fetch[k][1] = stride;
        constants.fetch[k][2] = fetch.vertexOffset();
        constants.fetch[k][3] = fetch.vertexFormat() | uint32_t(fetch.vertexSigned()) << 6 |
                                uint32_t(fetch.vertexInteger()) << 7 | uint32_t(fetch.vertexIndexRounded()) << 8 |
                                (uint32_t(fetch.vertexExpAdjust()) & 63) << 9 | fetch.destSwizzle() << 16;
    }
    return true;
}

}  // namespace lc::xenos
