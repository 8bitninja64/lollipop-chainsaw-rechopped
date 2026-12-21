// Shader Model 5.0 bytecode straight from Xenos microcode (see dxbc_emitter.h).
//
// Mirrors translator.cpp's HLSL statement by statement: same registers, same bindings, same
// helper semantics (XMul's 0 * x = 0, the alpha test epilogue, ApplySwizzle, ...), so the
// emitted code and FXC's compile of the HLSL compute the same values. tests/dxbc_emit_diff.cpp
// renders both and compares them. Token encodings follow Microsoft's
// d3d11TokenizedProgramFormat.hpp (values cross-checked with Xenia's dxbc.h, BSD-3).
//
#include "dxbc_emitter.h"
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <cmath>
#include <map>

namespace lc::xenos {
namespace {

// ---- Tokens -------------------------------------------------------------------------

enum Opcode : uint32_t {
    kAdd = 0, kAnd = 1, kBreak = 2, kBreakC = 3, kCase = 6, kDefault = 10, kDiscard = 13, kDiv = 14,
    kElse = 18, kEndIf = 21, kEndLoop = 22, kEndSwitch = 23, kEq = 24, kExp = 25, kFrc = 26, kFToI = 27,
    kFToU = 28, kGe = 29, kIAdd = 30, kIf = 31, kIEq = 32, kIGe = 33, kILt = 34, kIMax = 36, kIMin = 37,
    kINe = 39, kIShl = 41, kIShr = 42, kIToF = 43, kLog = 47, kLoop = 48, kLt = 49, kMin = 51, kMax = 52,
    kMov = 54, kMovC = 55, kMul = 56, kNe = 57, kOr = 60, kRet = 62, kRoundNe = 64, kRoundNi = 65,
    kRoundZ = 67, kRsq = 68, kSample = 69, kSampleL = 72, kSqrt = 75, kSwitch = 76, kSinCos = 77,
    kUShr = 85, kUToF = 86, kDclResource = 88, kDclConstantBuffer = 89, kDclSampler = 90,
    kDclInputPS = 98, kDclInputPSSgv = 99, kDclInputPSSiv = 100, kDclOutput = 101, kDclTemps = 104,
    kDclIndexableTemp = 105, kDclGlobalFlags = 106, kUbfe = 138, kIbfe = 139, kDp4 = 17, kIMad = 35,
    kF16ToF32 = 131, kDclResourceRaw = 161, kLdRaw = 165, kDclInputSgv = 96, kDclOutputSiv = 103,
};
constexpr uint32_t kSaturate = 1u << 13;
constexpr uint32_t kTestNonZero = 1u << 18;

enum OperandType : uint32_t {
    kTemp = 0, kInput = 1, kOutput = 2, kIndexableTemp = 3, kImmediate = 4, kSampler = 6, kResource = 7,
    kConstantBuffer = 8, kOutputDepth = 12, kNull = 13,
};

constexpr uint32_t swizzle(int x, int y, int z, int w) { return uint32_t(x | y << 2 | z << 4 | w << 6); }
constexpr uint32_t kXYZW = swizzle(0, 1, 2, 3);
uint32_t replicate(int c) { return swizzle(c, c, c, c); }
uint32_t floatBits(float f) {
    uint32_t u;
    std::memcpy(&u, &f, 4);
    return u;
}

struct Operand {
    uint32_t type = kTemp;
    uint32_t components = 4;  // 0, 1 or 4
    uint32_t mode = 1;        // 0 mask, 1 swizzle, 2 select one
    uint32_t select = kXYZW;  // mask bits, swizzle or component
    uint32_t dimensions = 1;
    uint32_t index[2] = {0, 0};
    bool relative[2] = {false, false};  // index = immediate + a temp component
    uint32_t relativeRegister = 0, relativeComponent = 0;
    uint32_t modifier = 0;  // 1 negate, 2 abs, 3 both
    uint32_t immediate[4] = {0, 0, 0, 0};

    Operand neg() const { Operand o = *this; o.modifier ^= 1; return o; }
    Operand abs() const { Operand o = *this; o.modifier = 2; return o; }
    Operand absIf(bool on) const { return on ? abs() : *this; }
    Operand negIf(bool on) const { return on ? neg() : *this; }

    void encode(std::vector<uint32_t>& out) const {
        uint32_t token = components == 0 ? 0 : components == 1 ? 1 : 2;
        if (components == 4 && type != kImmediate) token |= mode << 2 | select << 4;
        token |= type << 12 | dimensions << 20;
        for (uint32_t i = 0; i < dimensions; ++i) token |= (relative[i] ? 3u : 0u) << (22 + 3 * i);
        if (modifier) {
            out.push_back(token | 1u << 31);
            out.push_back(1 | modifier << 6);
        } else {
            out.push_back(token);
        }
        if (type == kImmediate)
            for (uint32_t i = 0; i < components; ++i) out.push_back(immediate[i]);
        for (uint32_t i = 0; i < dimensions; ++i) {
            out.push_back(index[i]);
            if (relative[i]) {
                out.push_back(2 | 2u << 2 | relativeComponent << 4 | kTemp << 12 | 1u << 20);
                out.push_back(relativeRegister);
            }
        }
    }
};

// Temps: Xenos r0-r63 keep their numbers; the emitter's own registers follow.
constexpr uint32_t kState = 64;    // x: ps (float), y: p (mask), z: a0 (int), w: aL (int)
constexpr uint32_t kV = 65;        // vector result
constexpr uint32_t kS = 66;        // x: scalar result; y, z: scalar operands a, b
constexpr uint32_t kSrc = 67;      // 67-69: vector sources 1-3
constexpr uint32_t kT = 70;        // 70-75: scratch
constexpr uint32_t kColor = 76;    // 76-79: oC0-oC3
constexpr uint32_t kDepth = 80;    // oDepth
constexpr uint32_t kFlow = 81;     // x: pc, y: loop depth, z: call depth, w: guard
// Vertex shaders: oPos, o0-o15, the fetch index (x, int) and the fetch's words.
constexpr uint32_t kPos = 82;
constexpr uint32_t kOut = 83;      // 83-98
constexpr uint32_t kFetch = 99;    // x: vfIndex, y: address, z: flags
constexpr uint32_t kWords = 100;   // fetched words
constexpr uint32_t kTempCount = 101;

// SharedConstants (cbuffer b1) rows, as translator.cpp's kPrelude declares them.
constexpr uint32_t kBools = 0, kLoops = 2, kVertexEndian = 18, kVertexBase = 22, kDraw = 57, kTextureSize = 26, kTextureSwizzle = 42, kPositionScale = 46,
                   kAlphaTest = 48, kTextureScale = 49, kColorExponent = 58, kSharedRows = 59, kClipRows = 7;

Operand dst(uint32_t reg, uint32_t mask = 0xF) {
    Operand o;
    o.mode = 0;
    o.select = mask;
    o.index[0] = reg;
    return o;
}
Operand src(uint32_t reg, uint32_t swz = kXYZW) {
    Operand o;
    o.select = swz;
    o.index[0] = reg;
    return o;
}
Operand one(uint32_t reg, int component) {
    Operand o;
    o.mode = 2;
    o.select = uint32_t(component);
    o.index[0] = reg;
    return o;
}
Operand input(uint32_t reg, uint32_t swz = kXYZW) {
    Operand o = src(reg, swz);
    o.type = kInput;
    return o;
}
Operand inputOne(uint32_t reg, int component) {
    Operand o = one(reg, component);
    o.type = kInput;
    return o;
}
Operand output(uint32_t reg, uint32_t mask = 0xF) {
    Operand o = dst(reg, mask);
    o.type = kOutput;
    return o;
}
Operand cb(uint32_t slot, uint32_t row, uint32_t swz = kXYZW) {
    Operand o = src(slot, swz);
    o.type = kConstantBuffer;
    o.dimensions = 2;
    o.index[1] = row;
    return o;
}
Operand cbOne(uint32_t slot, uint32_t row, int component) {
    Operand o = cb(slot, row);
    o.mode = 2;
    o.select = uint32_t(component);
    return o;
}
Operand imm4(uint32_t x, uint32_t y, uint32_t z, uint32_t w) {
    Operand o;
    o.type = kImmediate;
    o.dimensions = 0;
    o.immediate[0] = x, o.immediate[1] = y, o.immediate[2] = z, o.immediate[3] = w;
    return o;
}
Operand lf(float f) { return imm4(floatBits(f), floatBits(f), floatBits(f), floatBits(f)); }
Operand lf4(float x, float y, float z, float w) { return imm4(floatBits(x), floatBits(y), floatBits(z), floatBits(w)); }
Operand lu(uint32_t u) { return imm4(u, u, u, u); }
Operand li(int32_t i) { return lu(uint32_t(i)); }
Operand nullOperand() {
    Operand o;
    o.type = kNull;
    o.components = 0;
    o.dimensions = 0;
    return o;
}

constexpr float kFltMax = 3.402823466e+38f;
constexpr uint32_t kOneBits = 0x3F800000;

// ---- Container -------------------------------------------------------------------------

void md5Block(uint32_t h[4], const uint8_t* p) {
    static const uint32_t K[64] = {
        0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
        0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
        0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
        0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
        0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
        0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
        0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
        0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};
    static const int R[64] = {7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 5, 9,  14, 20, 5, 9,
                              14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
                              4, 11, 16, 23, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};
    uint32_t m[16];
    std::memcpy(m, p, 64);
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
    for (int i = 0; i < 64; ++i) {
        uint32_t f;
        int g;
        if (i < 16) f = (b & c) | (~b & d), g = i;
        else if (i < 32) f = (d & b) | (~d & c), g = (5 * i + 1) & 15;
        else if (i < 48) f = b ^ c ^ d, g = (3 * i + 5) & 15;
        else f = c ^ (b | ~d), g = (7 * i) & 15;
        const uint32_t t = d, x = a + f + K[i] + m[g];
        d = c, c = b, b = b + (x << R[i] | x >> (32 - R[i])), a = t;
    }
    h[0] += a, h[1] += b, h[2] += c, h[3] += d;
}

// Signature element (ISGN/OSGN).
struct Element {
    const char* name;
    uint32_t semanticIndex, systemValue, componentType, reg;
    uint8_t mask, rwMask;
};

std::vector<uint32_t> signature(const std::vector<Element>& elements) {
    std::vector<uint8_t> bytes(8 + 24 * elements.size());
    std::map<std::string, uint32_t> names;
    std::vector<uint8_t> strings;
    for (const auto& e : elements)
        if (!names.count(e.name)) {
            names[e.name] = uint32_t(bytes.size() + strings.size());
            strings.insert(strings.end(), e.name, e.name + std::strlen(e.name) + 1);
        }
    auto put = [&](size_t at, uint32_t v) { std::memcpy(&bytes[at], &v, 4); };
    put(0, uint32_t(elements.size()));
    put(4, 8);
    for (size_t i = 0; i < elements.size(); ++i) {
        const auto& e = elements[i];
        const size_t at = 8 + 24 * i;
        put(at, names[e.name]);
        put(at + 4, e.semanticIndex);
        put(at + 8, e.systemValue);
        put(at + 12, e.componentType);
        put(at + 16, e.reg);
        bytes[at + 20] = e.mask;
        bytes[at + 21] = e.rwMask;
    }
    bytes.insert(bytes.end(), strings.begin(), strings.end());
    while (bytes.size() % 4) bytes.push_back(0xAB);  // FXC pads string tables the same way
    std::vector<uint32_t> words(bytes.size() / 4);
    std::memcpy(words.data(), bytes.data(), bytes.size());
    return words;
}

std::vector<uint32_t> container(const std::vector<std::pair<uint32_t, std::vector<uint32_t>>>& chunks) {
    std::vector<uint32_t> out(8 + chunks.size(), 0);
    out[0] = 0x43425844;  // "DXBC"
    out[5] = 1;
    out[7] = uint32_t(chunks.size());
    for (size_t i = 0; i < chunks.size(); ++i) {
        out[8 + i] = uint32_t(out.size() * 4);
        out.push_back(chunks[i].first);
        out.push_back(uint32_t(chunks[i].second.size() * 4));
        out.insert(out.end(), chunks[i].second.begin(), chunks[i].second.end());
    }
    out[6] = uint32_t(out.size() * 4);
    writeDxbcChecksum(out);
    return out;
}

constexpr uint32_t fourcc(const char* s) {
    return uint32_t(uint8_t(s[0])) | uint32_t(uint8_t(s[1])) << 8 | uint32_t(uint8_t(s[2])) << 16 |
           uint32_t(uint8_t(s[3])) << 24;
}

// ---- Emitter ---------------------------------------------------------------------------

struct Emitter {
    const Program& program;
    const TranslatedShader& translated;
    const bool pixel;
    std::vector<uint32_t> code;  // instructions after the declarations
    std::string error;
    bool usedTemp[64] = {};
    bool relativeConstants = false;
    bool usesIndexableTemp = false;
    std::map<uint32_t, uint32_t> textureBindings;  // fetch constant | filters << 8 -> slot
    std::vector<ShaderInfo::Texture> textures;
    std::map<uint32_t, uint32_t> vertexBindings;   // vertex fetch constant -> slot
    std::vector<uint32_t> vertexConstants;
    uint32_t lastVertexConstant = 0, lastVertexStride = 0;

    Emitter(const Program& p, const TranslatedShader& t)
        : program(p), translated(t), pixel(p.type == ShaderType::Pixel) {}

    void fail(const std::string& what) {
        if (error.empty()) error = what;
    }

    void inst(uint32_t opcode, std::initializer_list<Operand> operands, uint32_t controls = 0) {
        const size_t at = code.size();
        code.push_back(0);
        for (const auto& o : operands) o.encode(code);
        code[at] = opcode | controls | uint32_t(code.size() - at) << 24;
    }
    void mov(const Operand& d, const Operand& s, bool saturate = false) { inst(kMov, {d, s}, saturate ? kSaturate : 0); }
    void ifTrue(const Operand& condition, bool nonZero = true) { inst(kIf, {condition}, nonZero ? kTestNonZero : 0); }
    void endIf() { inst(kEndIf, {}); }

    // ---- Operands ----

    uint32_t temp(uint32_t reg, bool relative) {
        if (relative) fail("relative temporaries");
        usedTemp[reg & 63] = true;
        return reg & 63;
    }

    // c[index], or c[clamp(index + a0/aL, 0, 255)] (the address goes to scratch kT+5).
    Operand constant(const AluInstruction& alu, uint32_t index, int constantSlot) {
        const bool relative = constantSlot == 0 ? alu.const0RelAbs() : alu.const1RelAbs();
        if (!relative) return cb(0, index);
        relativeConstants = true;
        inst(kIAdd, {dst(kT + 5, 1), one(kState, alu.addressAbsolute() ? 2 : 3), li(int32_t(index))});
        inst(kIMax, {dst(kT + 5, 1), one(kT + 5, 0), li(0)});
        inst(kIMin, {dst(kT + 5, 1), one(kT + 5, 0), li(255)});
        Operand o = cb(0, 0);
        o.relative[1] = true;
        o.relativeRegister = kT + 5;
        o.relativeComponent = 0;
        return o;
    }

    static int constantSlot(const AluInstruction& alu, int source) {
        for (int k = 1; k < source; ++k)
            if (!alu.sourceIsTemp(k)) return 1;
        return 0;
    }

    // A source register with its abs and negate modifiers, unswizzled.
    Operand sourceRegister(const AluInstruction& alu, int source) {
        const uint32_t reg = alu.sourceRegister(source);
        Operand o;
        bool absolute;
        if (alu.sourceIsTemp(source)) {
            o = src(temp(reg & 0x3F, reg & 0x40));
            absolute = reg & 0x80;
        } else {
            o = constant(alu, reg, constantSlot(alu, source));
            absolute = alu.absConstants();
        }
        return o.absIf(absolute).negIf(alu.negate(source));
    }

    // Materializes vector source n (1-3) swizzled into kSrc + n - 1.
    void vectorSource(const AluInstruction& alu, int source) {
        Operand o = sourceRegister(alu, source);
        const uint32_t sw = alu.swizzle(source);
        uint32_t s = 0;
        for (int i = 0; i < 4; ++i) s |= (((sw >> (i * 2)) + i) & 3) << (i * 2);
        o.select = s;
        mov(dst(kSrc + source - 1), o);
    }

    // XMul: (a == 0 || b == 0) ? 0 : a * b, per component of mask.
    void xmul(uint32_t destReg, uint32_t mask, const Operand& a, const Operand& b) {
        inst(kMul, {dst(kT, mask), a, b});
        inst(kEq, {dst(kT + 1, mask), a, lf(0.0f)});
        inst(kEq, {dst(kT + 2, mask), b, lf(0.0f)});
        inst(kOr, {dst(kT + 1, mask), src(kT + 1), src(kT + 2)});
        inst(kMovC, {dst(destReg, mask), src(kT + 1), lf(0.0f), src(kT)});
    }

    // ---- ALU ----

    void vectorOperation(const AluInstruction& alu) {
        const auto op = alu.vectorOpcode();
        int operands = 2;
        switch (op) {
        case VectorOpcode::Frac: case VectorOpcode::Trunc: case VectorOpcode::Floor: case VectorOpcode::MovA:
            operands = 1;
            break;
        case VectorOpcode::MulAdd: case VectorOpcode::CndEq: case VectorOpcode::CndGe: case VectorOpcode::CndGt:
        case VectorOpcode::Dot2Add:
            operands = 3;
            break;
        default:
            break;
        }
        // MovA reads two operands (max(a, b)) although the translator counts one: same here.
        const int read = op == VectorOpcode::MovA ? 2 : operands;
        for (int i = 1; i <= read; ++i) vectorSource(alu, i);
        const Operand a = src(kSrc), b = src(kSrc + 1), c = src(kSrc + 2), v = dst(kV);
        switch (op) {
        case VectorOpcode::Add: inst(kAdd, {v, a, b}); break;
        case VectorOpcode::Mul: xmul(kV, 0xF, a, b); break;
        case VectorOpcode::Max: inst(kMax, {v, a, b}); break;
        case VectorOpcode::Min: inst(kMin, {v, a, b}); break;
        case VectorOpcode::SetEq: inst(kEq, {v, a, b}); inst(kAnd, {v, src(kV), lu(kOneBits)}); break;
        case VectorOpcode::SetGt: inst(kLt, {v, b, a}); inst(kAnd, {v, src(kV), lu(kOneBits)}); break;
        case VectorOpcode::SetGe: inst(kGe, {v, a, b}); inst(kAnd, {v, src(kV), lu(kOneBits)}); break;
        case VectorOpcode::SetNe: inst(kNe, {v, a, b}); inst(kAnd, {v, src(kV), lu(kOneBits)}); break;
        case VectorOpcode::Frac: inst(kFrc, {v, a}); break;
        case VectorOpcode::Trunc: inst(kRoundZ, {v, a}); break;
        case VectorOpcode::Floor: inst(kRoundNi, {v, a}); break;
        case VectorOpcode::MulAdd: xmul(kV, 0xF, a, b); inst(kAdd, {v, src(kV), c}); break;
        case VectorOpcode::CndEq: inst(kEq, {dst(kT + 3), a, lf(0.0f)}); inst(kMovC, {v, src(kT + 3), b, c}); break;
        case VectorOpcode::CndGe: inst(kGe, {dst(kT + 3), a, lf(0.0f)}); inst(kMovC, {v, src(kT + 3), b, c}); break;
        case VectorOpcode::CndGt: inst(kLt, {dst(kT + 3), lf(0.0f), a}); inst(kMovC, {v, src(kT + 3), b, c}); break;
        case VectorOpcode::Dot4: case VectorOpcode::Dot3: {
            // m.x + m.y + m.z (+ m.w), left to right like the HLSL.
            xmul(kT + 3, 0xF, a, b);
            inst(kAdd, {dst(kT + 4, 1), one(kT + 3, 0), one(kT + 3, 1)});
            inst(kAdd, {dst(kT + 4, 1), one(kT + 4, 0), one(kT + 3, 2)});
            if (op == VectorOpcode::Dot4) inst(kAdd, {dst(kT + 4, 1), one(kT + 4, 0), one(kT + 3, 3)});
            mov(v, src(kT + 4, replicate(0)));
            break;
        }
        case VectorOpcode::Dot2Add:
            xmul(kT + 3, 0x3, a, b);
            inst(kAdd, {dst(kT + 4, 1), one(kT + 3, 0), one(kT + 3, 1)});
            inst(kAdd, {dst(kT + 4, 1), one(kT + 4, 0), one(kSrc + 2, 0)});
            mov(v, src(kT + 4, replicate(0)));
            break;
        case VectorOpcode::Cube: cubeVector(); break;
        case VectorOpcode::Max4:
            inst(kMax, {dst(kT + 3, 1), one(kSrc, 0), one(kSrc, 1)});
            inst(kMax, {dst(kT + 3, 2), one(kSrc, 2), one(kSrc, 3)});
            inst(kMax, {dst(kT + 3, 1), one(kT + 3, 0), one(kT + 3, 1)});
            mov(v, src(kT + 3, replicate(0)));
            break;
        case VectorOpcode::Dst:
            mov(dst(kV, 1), lf(1.0f));
            inst(kMul, {dst(kV, 2), one(kSrc, 1), one(kSrc + 1, 1)});
            mov(dst(kV, 4), one(kSrc, 2));
            mov(dst(kV, 8), one(kSrc + 1, 3));
            break;
        case VectorOpcode::MovA:
            loadAddress(2, one(kSrc, 3), true);
            inst(kMax, {v, a, b});
            break;
        case VectorOpcode::KillEq: case VectorOpcode::KillGt: case VectorOpcode::KillGe: case VectorOpcode::KillNe: {
            const Operand t = dst(kT + 3);
            if (op == VectorOpcode::KillEq) inst(kEq, {t, a, b});
            else if (op == VectorOpcode::KillGt) inst(kLt, {t, b, a});
            else if (op == VectorOpcode::KillGe) inst(kGe, {t, a, b});
            else inst(kNe, {t, a, b});
            inst(kOr, {dst(kT + 3, 3), src(kT + 3, swizzle(0, 1, 0, 1)), src(kT + 3, swizzle(2, 3, 2, 3))});
            inst(kOr, {dst(kT + 3, 1), one(kT + 3, 0), one(kT + 3, 1)});
            if (pixel) inst(kDiscard, {one(kT + 3, 0)}, kTestNonZero);
            inst(kAnd, {v, src(kT + 3, replicate(0)), lu(kOneBits)});
            break;
        }
        case VectorOpcode::PredSetEqPush: case VectorOpcode::PredSetNePush: case VectorOpcode::PredSetGtPush:
        case VectorOpcode::PredSetGePush: {
            // p = a.w == 0 && b.w cmp 0; v = (p ? 0 : a.x + 1).xxxx
            inst(kEq, {dst(kT + 3, 1), one(kSrc, 3), lf(0.0f)});
            const Operand bw = one(kSrc + 1, 3);
            if (op == VectorOpcode::PredSetEqPush) inst(kEq, {dst(kT + 3, 2), bw, lf(0.0f)});
            else if (op == VectorOpcode::PredSetNePush) inst(kNe, {dst(kT + 3, 2), bw, lf(0.0f)});
            else if (op == VectorOpcode::PredSetGtPush) inst(kLt, {dst(kT + 3, 2), lf(0.0f), bw});
            else inst(kGe, {dst(kT + 3, 2), bw, lf(0.0f)});
            inst(kAnd, {dst(kState, 2), one(kT + 3, 0), one(kT + 3, 1)});
            inst(kAdd, {dst(kT + 3, 1), one(kSrc, 0), lf(1.0f)});
            inst(kMovC, {v, one(kState, 1), lf(0.0f), src(kT + 3, replicate(0))});
            break;
        }
        default:
            fail("vector opcode " + std::to_string(uint32_t(op)));
            break;
        }
    }

    // a0 (component 2) = int(clamp(floor(x [+ 0.5]), -256, 255)).
    void loadAddress(int component, const Operand& x, bool round) {
        if (round) inst(kAdd, {dst(kT + 4, 1), x, lf(0.5f)});
        else mov(dst(kT + 4, 1), x);
        inst(kRoundNi, {dst(kT + 4, 1), one(kT + 4, 0)});
        inst(kMax, {dst(kT + 4, 1), one(kT + 4, 0), lf(-256.0f)});
        inst(kMin, {dst(kT + 4, 1), one(kT + 4, 0), lf(255.0f)});
        inst(kFToI, {dst(kState, 1u << component), one(kT + 4, 0)});
    }

    // CUBE: src.zzxy and src.yxzz operands; the direction is (s.z, s.w, s.x) of the first.
    void cubeVector() {
        // d = kT+3 (xyz), |d| = kT+4.
        mov(dst(kT + 3, 7), src(kSrc, swizzle(2, 3, 0, 0)));
        mov(dst(kT + 4, 7), src(kT + 3).abs());
        // z major: a.z >= a.x && a.z >= a.y
        inst(kGe, {dst(kT + 1, 1), one(kT + 4, 2), one(kT + 4, 0)});
        inst(kGe, {dst(kT + 1, 2), one(kT + 4, 2), one(kT + 4, 1)});
        inst(kAnd, {dst(kT + 1, 1), one(kT + 1, 0), one(kT + 1, 1)});
        ifTrue(one(kT + 1, 0));
        {
            inst(kLt, {dst(kT + 2, 1), one(kT + 3, 2), lf(0.0f)});
            mov(dst(kV, 1), one(kT + 3, 1).neg());
            inst(kMovC, {dst(kV, 2), one(kT + 2, 0), one(kT + 3, 0).neg(), one(kT + 3, 0)});
            inst(kAdd, {dst(kV, 4), one(kT + 3, 2), one(kT + 3, 2)});
            inst(kMovC, {dst(kV, 8), one(kT + 2, 0), lf(5.0f), lf(4.0f)});
        }
        inst(kElse, {});
        inst(kGe, {dst(kT + 1, 1), one(kT + 4, 1), one(kT + 4, 0)});
        ifTrue(one(kT + 1, 0));
        {
            inst(kLt, {dst(kT + 2, 1), one(kT + 3, 1), lf(0.0f)});
            inst(kMovC, {dst(kV, 1), one(kT + 2, 0), one(kT + 3, 2).neg(), one(kT + 3, 2)});
            mov(dst(kV, 2), one(kT + 3, 0));
            inst(kAdd, {dst(kV, 4), one(kT + 3, 1), one(kT + 3, 1)});
            inst(kMovC, {dst(kV, 8), one(kT + 2, 0), lf(3.0f), lf(2.0f)});
        }
        inst(kElse, {});
        {
            inst(kLt, {dst(kT + 2, 1), one(kT + 3, 0), lf(0.0f)});
            mov(dst(kV, 1), one(kT + 3, 1).neg());
            inst(kMovC, {dst(kV, 2), one(kT + 2, 0), one(kT + 3, 2), one(kT + 3, 2).neg()});
            inst(kAdd, {dst(kV, 4), one(kT + 3, 0), one(kT + 3, 0)});
            inst(kMovC, {dst(kV, 8), one(kT + 2, 0), lf(1.0f), lf(0.0f)});
        }
        endIf();
        endIf();
    }

    // Scalar operands a (kS.y) and b (kS.z), from src3's W and X swizzle slots.
    void scalarSources(const AluInstruction& alu) {
        const uint32_t sw = alu.swizzle(3);
        const int componentA = int(((sw >> 6) + 3) & 3), componentB = int(sw & 3);
        if (alu.isScalarConstantOp()) {
            Operand c = constant(alu, alu.sourceRegister(3), constantSlot(alu, 3)).absIf(alu.absConstants());
            c.mode = 2;
            c.select = uint32_t(componentA);
            mov(dst(kS, 2), c.negIf(alu.negate(3)));
            Operand t = one(temp(alu.scalarConstantOpTemp(), false), componentB).absIf(alu.absConstants());
            mov(dst(kS, 4), t.negIf(alu.negate(3)));
        } else {
            Operand o = sourceRegister(alu, 3);
            o.mode = 2;
            o.select = uint32_t(componentA);
            mov(dst(kS, 2), o);
            o.select = uint32_t(componentB);
            mov(dst(kS, 4), o);
        }
    }

    // isfinite(x) into kT+3.x for a select-one operand.
    void isFinite(uint32_t destComponent, const Operand& x) {
        inst(kAnd, {dst(kT + 3, 1u << destComponent), x, lu(0x7F800000)});
        inst(kINe, {dst(kT + 3, 1u << destComponent), one(kT + 3, int(destComponent)), lu(0x7F800000)});
    }

    void predicate(uint32_t opcode, const Operand& a, const Operand& b, bool swap = false) {
        inst(opcode, {dst(kState, 2), swap ? b : a, swap ? a : b});
    }

    void scalarOperation(const AluInstruction& alu) {
        const auto op = alu.scalarOpcode();
        scalarSources(alu);
        const Operand a = one(kS, 1), b = one(kS, 2), ps = one(kState, 0), s = dst(kS, 1), p = one(kState, 1);
        auto setFloat = [&](uint32_t opcode, bool swap) {
            inst(opcode, {s, swap ? lf(0.0f) : a, swap ? a : lf(0.0f)});
            inst(kAnd, {s, one(kS, 0), lu(kOneBits)});
        };
        switch (op) {
        case ScalarOpcode::Add: inst(kAdd, {s, a, b}); break;
        case ScalarOpcode::AddPrev: inst(kAdd, {s, a, ps}); break;
        case ScalarOpcode::Mul: case ScalarOpcode::MulConst0: case ScalarOpcode::MulConst1: xmul(kS, 1, a, b); break;
        case ScalarOpcode::MulPrev: xmul(kS, 1, a, ps); break;
        case ScalarOpcode::MulPrev2: {
            // (ps == -max || !isfinite(ps) || !isfinite(b) || b <= 0) ? -max : a * ps
            inst(kEq, {dst(kT + 4, 1), ps, lf(-kFltMax)});
            isFinite(0, ps);
            isFinite(1, b);
            inst(kGe, {dst(kT + 4, 2), lf(0.0f), b});
            inst(kOr, {dst(kT + 4, 1), one(kT + 4, 0), one(kT + 4, 1)});
            inst(kAnd, {dst(kT + 3, 1), one(kT + 3, 0), one(kT + 3, 1)});
            inst(kMul, {dst(kT + 4, 4), a, ps});
            inst(kMovC, {s, one(kT + 3, 0), one(kT + 4, 2), lf(-kFltMax)});
            inst(kMovC, {s, one(kT + 4, 0), lf(-kFltMax), one(kS, 0)});
            break;
        }
        case ScalarOpcode::Max: inst(kMax, {s, a, b}); break;
        case ScalarOpcode::Min: inst(kMin, {s, a, b}); break;
        case ScalarOpcode::SetEq: setFloat(kEq, false); break;
        case ScalarOpcode::SetGt: setFloat(kLt, true); break;
        case ScalarOpcode::SetGe: setFloat(kGe, false); break;
        case ScalarOpcode::SetNe: setFloat(kNe, false); break;
        case ScalarOpcode::Frac: inst(kFrc, {s, a}); break;
        case ScalarOpcode::Trunc: inst(kRoundZ, {s, a}); break;
        case ScalarOpcode::Floor: inst(kRoundNi, {s, a}); break;
        case ScalarOpcode::ExpIeee: inst(kExp, {s, a}); break;
        case ScalarOpcode::LogClamp:
            inst(kLog, {s, a});
            inst(kMax, {s, one(kS, 0), lf(-kFltMax)});
            inst(kEq, {dst(kT + 4, 1), a, lf(0.0f)});
            inst(kMovC, {s, one(kT + 4, 0), lf(-kFltMax), one(kS, 0)});
            break;
        case ScalarOpcode::LogIeee: inst(kLog, {s, a}); break;
        case ScalarOpcode::RecipClamp:
            inst(kDiv, {s, lf(1.0f), a});
            inst(kMax, {s, one(kS, 0), lf(-kFltMax)});
            inst(kMin, {s, one(kS, 0), lf(kFltMax)});
            break;
        case ScalarOpcode::RecipFf: case ScalarOpcode::RsqFf:
            if (op == ScalarOpcode::RecipFf) inst(kDiv, {s, lf(1.0f), a});
            else inst(kRsq, {s, a});
            // isinf: (bits & 0x7FFFFFFF) == 0x7F800000
            inst(kAnd, {dst(kT + 4, 1), one(kS, 0), lu(0x7FFFFFFF)});
            inst(kIEq, {dst(kT + 4, 1), one(kT + 4, 0), lu(0x7F800000)});
            inst(kMovC, {s, one(kT + 4, 0), lf(0.0f), one(kS, 0)});
            break;
        case ScalarOpcode::RecipIeee: inst(kDiv, {s, lf(1.0f), a}); break;
        case ScalarOpcode::RsqClamp:
            inst(kRsq, {s, a});
            inst(kMax, {s, one(kS, 0), lf(-kFltMax)});
            inst(kMin, {s, one(kS, 0), lf(kFltMax)});
            break;
        case ScalarOpcode::RsqIeee: inst(kRsq, {s, a}); break;
        case ScalarOpcode::MovA: loadAddress(2, a, true); inst(kMax, {s, a, b}); break;
        case ScalarOpcode::MovAFloor: loadAddress(2, a, false); inst(kMax, {s, a, b}); break;
        case ScalarOpcode::Sub: case ScalarOpcode::SubConst0: case ScalarOpcode::SubConst1: inst(kAdd, {s, a, b.neg()}); break;
        case ScalarOpcode::SubPrev: inst(kAdd, {s, a, ps.neg()}); break;
        case ScalarOpcode::AddConst0: case ScalarOpcode::AddConst1: inst(kAdd, {s, a, b}); break;
        case ScalarOpcode::PredSetEq: case ScalarOpcode::PredSetNe: case ScalarOpcode::PredSetGt:
        case ScalarOpcode::PredSetGe:
            if (op == ScalarOpcode::PredSetEq) predicate(kEq, a, lf(0.0f));
            else if (op == ScalarOpcode::PredSetNe) predicate(kNe, a, lf(0.0f));
            else if (op == ScalarOpcode::PredSetGt) predicate(kLt, a, lf(0.0f), true);
            else predicate(kGe, a, lf(0.0f));
            inst(kMovC, {s, p, lf(0.0f), lf(1.0f)});
            break;
        case ScalarOpcode::PredSetInv:
            // p = a == 1; s = p ? 0 : (a == 0 ? 1 : a)
            predicate(kEq, a, lf(1.0f));
            inst(kEq, {dst(kT + 4, 1), a, lf(0.0f)});
            inst(kMovC, {s, one(kT + 4, 0), lf(1.0f), a});
            inst(kMovC, {s, p, lf(0.0f), one(kS, 0)});
            break;
        case ScalarOpcode::PredSetPop:
            // p = a - 1 <= 0; s = p ? 0 : a - 1
            inst(kAdd, {dst(kT + 4, 1), a, lf(-1.0f)});
            inst(kGe, {dst(kState, 2), lf(0.0f), one(kT + 4, 0)});
            inst(kMovC, {s, p, lf(0.0f), one(kT + 4, 0)});
            break;
        case ScalarOpcode::PredSetClr:
            mov(dst(kState, 2), lu(0));
            mov(s, lf(kFltMax));
            break;
        case ScalarOpcode::PredSetRestore:
            predicate(kEq, a, lf(0.0f));
            inst(kMovC, {s, p, lf(0.0f), a});
            break;
        case ScalarOpcode::KillEq: case ScalarOpcode::KillGt: case ScalarOpcode::KillGe: case ScalarOpcode::KillNe:
        case ScalarOpcode::KillOne: {
            const Operand t = dst(kT + 4, 1);
            if (op == ScalarOpcode::KillEq) inst(kEq, {t, a, lf(0.0f)});
            else if (op == ScalarOpcode::KillGt) inst(kLt, {t, lf(0.0f), a});
            else if (op == ScalarOpcode::KillGe) inst(kGe, {t, a, lf(0.0f)});
            else if (op == ScalarOpcode::KillNe) inst(kNe, {t, a, lf(0.0f)});
            else inst(kEq, {t, a, lf(1.0f)});
            if (pixel) inst(kDiscard, {one(kT + 4, 0)}, kTestNonZero);
            inst(kAnd, {s, one(kT + 4, 0), lu(kOneBits)});
            break;
        }
        case ScalarOpcode::SqrtIeee: inst(kSqrt, {s, a}); break;
        case ScalarOpcode::Sin: inst(kSinCos, {s, nullOperand(), a}); break;
        case ScalarOpcode::Cos: inst(kSinCos, {nullOperand(), s, a}); break;
        case ScalarOpcode::RetainPrev: mov(s, ps); break;
        default:
            fail("scalar opcode " + std::to_string(uint32_t(op)));
            break;
        }
    }

    // Destination register for exports (pixel): oC0-3, oDepth, or nothing (memexport,
    // other targets: the HLSL writes oDiscard, which is never read).
    bool exportRegister(uint32_t dest, uint32_t& reg) {
        if (!pixel) {
            if (dest == 62) reg = kPos;
            else if (dest < 16) reg = kOut + dest;
            else return false;  // oPoint, memexport: never read
            return true;
        }
        if (dest < 4) {
            reg = kColor + dest;
            return true;
        }
        if (dest == 61) {
            reg = kDepth;
            return true;
        }
        return false;
    }

    void emitAlu(const AluInstruction& alu) {
        const auto vop = alu.vectorOpcode();
        const bool vectorActive = alu.vectorWriteMask() || uint32_t(vop) >= uint32_t(VectorOpcode::PredSetEqPush);
        if (alu.predicated()) ifTrue(one(kState, 1), alu.predicateCondition());
        if (vectorActive) {
            vectorOperation(alu);
            if (alu.vectorClamp()) mov(dst(kV), src(kV), true);
        }
        scalarOperation(alu);
        if (alu.scalarClamp()) mov(dst(kS, 1), one(kS, 0), true);
        if (alu.exportData()) {
            const uint32_t vectorMask = alu.vectorWriteMask(), scalarMask = alu.scalarWriteMask();
            const uint32_t fromVector = vectorMask & ~scalarMask, fromScalar = scalarMask & ~vectorMask;
            const uint32_t ones = vectorMask & scalarMask;
            const uint32_t zeros = alu.scalarDestRelative() ? 0xF & ~(vectorMask | scalarMask) : 0;
            uint32_t reg;
            if (exportRegister(alu.vectorDest(), reg)) {
                if (fromVector) mov(dst(reg, fromVector), src(kV));
                if (fromScalar) mov(dst(reg, fromScalar), src(kS, replicate(0)));
                if (ones) mov(dst(reg, ones), lf(1.0f));
                if (zeros) mov(dst(reg, zeros), lf(0.0f));
            }
        } else {
            if (vectorActive && alu.vectorWriteMask())
                mov(dst(temp(alu.vectorDest(), alu.vectorDestRelative()), alu.vectorWriteMask()), src(kV));
            if (alu.scalarWriteMask())
                mov(dst(temp(alu.scalarDest(), alu.scalarDestRelative()), alu.scalarWriteMask()), src(kS, replicate(0)));
        }
        mov(dst(kState, 1), one(kS, 0));
        if (alu.predicated()) endIf();
    }

    // ---- Fetch ----

    // dest.c = value.select for the components the fetch writes (0-3 select, 4 = 0, 5 = 1).
    void fetchDestination(const FetchInstruction& fetch, uint32_t valueReg) {
        const uint32_t reg = temp(fetch.destRegister(), fetch.destRelative());
        for (int i = 0; i < 4; ++i) {
            const uint32_t select = (fetch.destSwizzle() >> (i * 3)) & 7;
            if (select >= 6) continue;
            if (select < 4) mov(dst(reg, 1u << i), one(valueReg, int(select)));
            else mov(dst(reg, 1u << i), lf(select == 4 ? 0.0f : 1.0f));
        }
    }

    // CubeDirection(coords in kT+3.xyz) into kT+3.xyz.
    void cubeDirection() {
        // s = (y - 1.5) * 2, t = (x - 1.5) * 2 in kT+4.xy; face in kT+4.z.
        inst(kAdd, {dst(kT + 4, 3), src(kT + 3, swizzle(1, 0, 0, 0)), lf(-1.5f)});
        inst(kAdd, {dst(kT + 4, 3), src(kT + 4), src(kT + 4)});
        inst(kFToU, {dst(kT + 4, 4), one(kT + 3, 2)});
        const Operand s = one(kT + 4, 0), t = one(kT + 4, 1);
        // Default: face 5 (-s, -t, -1).
        mov(dst(kT + 3, 1), s.neg());
        mov(dst(kT + 3, 2), t.neg());
        mov(dst(kT + 3, 4), lf(-1.0f));
        auto set = [&](uint32_t face, const Operand& x, const Operand& y, const Operand& z) {
            inst(kIEq, {dst(kT + 5, 1), one(kT + 4, 2), lu(face)});
            inst(kMovC, {dst(kT + 3, 1), one(kT + 5, 0), x, one(kT + 3, 0)});
            inst(kMovC, {dst(kT + 3, 2), one(kT + 5, 0), y, one(kT + 3, 1)});
            inst(kMovC, {dst(kT + 3, 4), one(kT + 5, 0), z, one(kT + 3, 2)});
        };
        set(4, s, t.neg(), lf(1.0f));
        set(3, s, lf(-1.0f), t.neg());
        set(2, s, lf(1.0f), t);
        set(1, lf(-1.0f), t.neg(), s);
        set(0, lf(1.0f), t.neg(), s.neg());
    }

    // ---- Vertex fetch ----

    // SwapEndian(value, mode) in place; mode is a uint operand (0-3). Uses kT and kT+1.
    void swapEndian(uint32_t reg, int c, const Operand& mode) {
        const Operand v = one(reg, c);
        inst(kAnd, {dst(kT, 1), v, lu(0x00FF00FF)});
        inst(kIShl, {dst(kT, 1), one(kT, 0), lu(8)});
        inst(kUShr, {dst(kT, 2), v, lu(8)});
        inst(kAnd, {dst(kT, 2), one(kT, 1), lu(0x00FF00FF)});
        inst(kOr, {dst(kT, 1), one(kT, 0), one(kT, 1)});  // mode 1: bytes swapped in each half
        inst(kIShl, {dst(kT, 2), v, lu(16)});
        inst(kUShr, {dst(kT, 4), v, lu(16)});
        inst(kOr, {dst(kT, 2), one(kT, 1), one(kT, 2)});  // mode 3: halves swapped
        inst(kIShl, {dst(kT, 4), one(kT, 0), lu(16)});
        inst(kUShr, {dst(kT, 8), one(kT, 0), lu(16)});
        inst(kOr, {dst(kT, 4), one(kT, 2), one(kT, 3)});  // mode 2: all bytes reversed
        inst(kIEq, {dst(kT + 1, 7), mode, imm4(1, 2, 3, 0)});
        const Operand out = dst(reg, 1u << c);
        inst(kMovC, {out, one(kT + 1, 0), one(kT, 0), v});
        inst(kMovC, {out, one(kT + 1, 1), one(kT, 2), one(reg, c)});
        inst(kMovC, {out, one(kT + 1, 2), one(kT, 1), one(reg, c)});
    }

    void loadRaw(uint32_t reg, int c, const Operand& address, uint32_t resource) {
        Operand r = src(resource, replicate(0));
        r.type = kResource;
        inst(kLdRaw, {dst(reg, 1u << c), address, r});
    }

    // vertexIndex + g_draw.y into r0.x (vertex prologue).
    void vertexIndex() {
        const Operand id = inputOne(0, 0), drawX = cbOne(1, kDraw, 0), drawZ = cbOne(1, kDraw, 2);
        inst(kIEq, {dst(kT + 2, 1), drawX, lu(0xFFFFFFFFu)});
        ifTrue(one(kT + 2, 0));
        mov(dst(kFetch, 1), id);
        inst(kElse, {});
        inst(kAnd, {dst(kT + 2, 1), drawZ, lu(1)});
        ifTrue(one(kT + 2, 0));
        {
            // MirrorIndex: the guest's index list in physical memory.
            inst(kUbfe, {dst(kT + 2, 8), lu(2), lu(2), drawZ});
            inst(kAnd, {dst(kT + 2, 1), drawZ, lu(2)});
            ifTrue(one(kT + 2, 0));
            inst(kIShl, {dst(kT + 2, 2), id, lu(2)});
            inst(kIAdd, {dst(kT + 2, 2), one(kT + 2, 1), drawX});
            loadRaw(kFetch, 0, one(kT + 2, 1), 1);
            swapEndian(kFetch, 0, one(kT + 2, 3));
            inst(kElse, {});
            inst(kAnd, {dst(kT + 2, 2), id, lu(~1u)});
            inst(kIShl, {dst(kT + 2, 2), one(kT + 2, 1), lu(1)});
            inst(kIAdd, {dst(kT + 2, 2), one(kT + 2, 1), drawX});
            loadRaw(kFetch, 0, one(kT + 2, 1), 1);
            swapEndian(kFetch, 0, one(kT + 2, 3));
            inst(kAnd, {dst(kT + 2, 4), id, lu(1)});
            inst(kUShr, {dst(kT + 3, 1), one(kFetch, 0), lu(16)});
            inst(kAnd, {dst(kT + 3, 2), one(kFetch, 0), lu(0xFFFF)});
            inst(kMovC, {dst(kFetch, 1), one(kT + 2, 2), one(kT + 3, 0), one(kT + 3, 1)});
            endIf();
        }
        inst(kElse, {});
        inst(kIShl, {dst(kT + 2, 2), id, lu(2)});
        inst(kIAdd, {dst(kT + 2, 2), one(kT + 2, 1), drawX});
        loadRaw(kFetch, 0, one(kT + 2, 1), 0);
        endIf();
        endIf();
        inst(kIAdd, {dst(kFetch, 1), one(kFetch, 0), cbOne(1, kDraw, 1)});
        inst(kUToF, {dst(0, 1), one(kFetch, 0)});
    }

    static uint32_t vertexFormatWords(uint32_t format) {
        switch (format) {
        case 26: case 32: case 34: case 37: return 2;
        case 35: case 38: return 4;
        case 57: return 3;
        default: return 1;
        }
    }

    void emitVertexFetch(const FetchInstruction& fetch) {
        uint32_t constant = fetch.vertexConstant();
        if (fetch.isMiniFetch()) {
            constant = lastVertexConstant;
        } else {
            lastVertexConstant = constant;
            lastVertexStride = fetch.vertexStride();
            const uint32_t reg = temp(fetch.sourceRegister(), fetch.sourceRelative());
            const Operand x = one(reg, int(fetch.vertexSourceComponent()));
            if (fetch.vertexIndexRounded()) inst(kAdd, {dst(kT + 4, 1), x, lf(0.5f)});
            else mov(dst(kT + 4, 1), x);
            inst(kRoundNi, {dst(kT + 4, 1), one(kT + 4, 0)});
            inst(kFToI, {dst(kFetch, 1), one(kT + 4, 0)});
        }
        auto [it, inserted] = vertexBindings.emplace(constant, uint32_t(vertexBindings.size()));
        if (inserted) vertexConstants.push_back(constant);
        const uint32_t slot = it->second;
        // address = g_vertexBase[slot] + uint(vfIndex * stride + offset) * 4
        inst(kIMad, {dst(kFetch, 2), one(kFetch, 0), li(int32_t(lastVertexStride)), li(int32_t(fetch.vertexOffset()))});
        inst(kIShl, {dst(kFetch, 2), one(kFetch, 1), lu(2)});
        inst(kIAdd, {dst(kFetch, 2), one(kFetch, 1), cbOne(1, kVertexBase + slot / 4, int(slot % 4))});
        mov(dst(kFetch, 4), cbOne(1, kVertexEndian + slot / 4, int(slot % 4)));
        inst(kAnd, {dst(kFetch, 8), one(kFetch, 2), lu(3)});
        inst(kAnd, {dst(kFetch, 4), one(kFetch, 2), lu(4)});
        const uint32_t format = fetch.vertexFormat();
        const uint32_t words = vertexFormatWords(format);
        for (uint32_t n = 0; n < words; ++n) {
            // VertexLoad: (flags & 4) ? guestMemory : guestData, then SwapEndian(flags & 3).
            inst(kIAdd, {dst(kT + 2, 4), one(kFetch, 1), lu(n * 4)});
            loadRaw(kT + 2, 0, one(kT + 2, 2), 0);
            loadRaw(kT + 2, 1, one(kT + 2, 2), 1);
            inst(kMovC, {dst(kWords, 1u << n), one(kFetch, 2), one(kT + 2, 1), one(kT + 2, 0)});
            swapEndian(kWords, int(n), one(kFetch, 3));
        }
        const bool isSigned = fetch.vertexSigned(), normalized = !fetch.vertexInteger();
        const uint32_t value = kT + 3;
        mov(dst(value), lf4(0.0f, 0.0f, 0.0f, 1.0f));
        // Component c from bits [offset, offset + width) of word n.
        auto component = [&](int c, uint32_t n, uint32_t offset, uint32_t width) {
            inst(isSigned ? kIbfe : kUbfe, {dst(kT + 4, 1u << c), lu(width), lu(offset), one(kWords, int(n))});
            inst(isSigned ? kIToF : kUToF, {dst(value, 1u << c), one(kT + 4, c)});
            if (normalized) {
                const uint32_t range = isSigned ? (1u << (width - 1)) - 1 : (1u << width) - 1;
                inst(kDiv, {dst(value, 1u << c), one(value, c), lf(float(range))});
                if (isSigned) inst(kMax, {dst(value, 1u << c), one(value, c), lf(-1.0f)});
            }
        };
        switch (format) {
        case 6: for (int c = 0; c < 4; ++c) component(c, 0, 8 * c, 8); break;
        case 7: component(0, 0, 0, 10); component(1, 0, 10, 10); component(2, 0, 20, 10); component(3, 0, 30, 2); break;
        case 16: component(0, 0, 0, 11); component(1, 0, 11, 11); component(2, 0, 22, 10); break;
        case 17: component(0, 0, 0, 10); component(1, 0, 10, 11); component(2, 0, 21, 11); break;
        case 25: component(0, 0, 0, 16); component(1, 0, 16, 16); mov(dst(value, 4), lf(0.0f)); break;
        case 26: component(0, 0, 0, 16); component(1, 0, 16, 16); component(2, 1, 0, 16); component(3, 1, 16, 16); break;
        case 31: case 32:
            inst(kUShr, {dst(kT + 4, 2), one(kWords, 0), lu(16)});
            mov(dst(kT + 4, 1), one(kWords, 0));
            if (format == 32) {
                inst(kUShr, {dst(kT + 4, 8), one(kWords, 1), lu(16)});
                mov(dst(kT + 4, 4), one(kWords, 1));
                inst(kF16ToF32, {dst(value, 0xF), src(kT + 4)});
            } else {
                inst(kF16ToF32, {dst(value, 0x3), src(kT + 4)});
                mov(dst(value, 4), lf(0.0f));
            }
            break;
        case 33: case 34: case 35: {
            const int count = format == 35 ? 4 : int(format) - 32;
            for (int c = 0; c < count; ++c) {
                inst(isSigned ? kIToF : kUToF, {dst(value, 1u << c), one(kWords, c)});
                if (normalized)
                    inst(kDiv, {dst(value, 1u << c), one(value, c), lf(isSigned ? 2147483647.0f : 4294967295.0f)});
            }
            break;
        }
        case 36: case 37: case 38: case 57: {
            const int count = format == 57 ? 3 : format == 38 ? 4 : int(format) - 35;
            mov(dst(value, (1u << count) - 1), src(kWords));
            break;
        }
        default:
            fail("vertex format " + std::to_string(format));
            break;
        }
        if (fetch.vertexExpAdjust()) {
            const int e = fetch.vertexExpAdjust();
            inst(kMul, {dst(value), src(value), lf(std::ldexp(1.0f, e))});
        }
        fetchDestination(fetch, value);
    }

    void emitTextureFetch(const FetchInstruction& fetch, bool weights) {
        const uint32_t constant = fetch.textureConstant();
        const uint32_t dimension = fetch.dimension() == 3 ? 4 : fetch.dimension() + 1;
        const uint32_t filters = fetch.magFilter() | fetch.minFilter() << 2 | fetch.mipFilter() << 4;
        auto [it, inserted] = textureBindings.emplace(constant | filters << 8, uint32_t(textureBindings.size()));
        if (inserted) textures.push_back({constant, dimension, filters});
        else if (textures[it->second].dimension != dimension) fail("texture constant used with several dimensions");
        const uint32_t slot = it->second;
        const uint32_t count = dimension == 1 ? 1 : dimension == 2 ? 2 : 3;
        const uint32_t countMask = (1u << count) - 1;
        // uv in kT+3
        const uint32_t sourceReg = temp(fetch.sourceRegister(), fetch.sourceRelative());
        uint32_t sw = 0;
        for (uint32_t i = 0; i < 4; ++i) sw |= ((fetch.textureSourceSwizzle() >> (std::min(i, count - 1) * 2)) & 3) << (i * 2);
        mov(dst(kT + 3), lf(0.0f));
        mov(dst(kT + 3, countMask), src(sourceReg, sw));
        const Operand size = cb(1, kTextureSize + slot);
        if (dimension == 4) {
            cubeDirection();
        } else {
            if (fetch.unnormalizedCoordinates()) inst(kDiv, {dst(kT + 3, countMask), src(kT + 3), size});
            if (fetch.offsetX() || fetch.offsetY() || fetch.offsetZ()) {
                inst(kDiv, {dst(kT + 4, countMask),
                            lf4(fetch.offsetX() * 0.5f, fetch.offsetY() * 0.5f, fetch.offsetZ() * 0.5f, 0.0f), size});
                inst(kAdd, {dst(kT + 3, countMask), src(kT + 3), src(kT + 4)});
            }
            if (count <= 2) {
                const uint32_t base = slot % 2 ? 2 : 0;
                inst(kMul, {dst(kT + 3, countMask), src(kT + 3), cb(1, kTextureScale + slot / 2, swizzle(base, base + 1, 0, 0))});
            }
        }
        if (weights && dimension != 4) {
            // frac(uv * size - 0.5), zero beyond the coordinate count.
            inst(kMul, {dst(kT + 4), src(kT + 3), size});
            inst(kAdd, {dst(kT + 4), src(kT + 4), lf(-0.5f)});
            mov(dst(kT + 2), lf(0.0f));
            inst(kFrc, {dst(kT + 2, countMask), src(kT + 4)});
            fetchDestination(fetch, kT + 2);
            return;
        }
        Operand resource = src(slot + (pixel ? 0 : 8));
        resource.type = kResource;
        Operand sampler;
        sampler.type = kSampler;
        sampler.components = 0;
        sampler.index[0] = slot;
        if (pixel && !fetch.useRegisterLod()) inst(kSample, {dst(kT + 2), src(kT + 3), resource, sampler});
        else inst(kSampleL, {dst(kT + 2), src(kT + 3), resource, sampler, lf(0.0f)});
        inst(kMul, {dst(kT + 2), src(kT + 2), cb(1, kTextureSize + slot, replicate(3))});
        applySwizzle(cbOne(1, kTextureSwizzle + slot / 4, int(slot % 4)));
        fetchDestination(fetch, kT + 2);
    }

    // ApplySwizzle(kT+2, swizzle word) in place.
    void applySwizzle(const Operand& word) {
        mov(dst(kT + 4, 1), word);
        const Operand w = one(kT + 4, 0);
        // Gamma components (bits 16-19): pow(saturate(v), 2.2).
        inst(kAnd, {dst(kT + 5), src(kT + 4, replicate(0)), imm4(1u << 16, 1u << 17, 1u << 18, 1u << 19)});
        mov(dst(kT + 1), src(kT + 2), true);
        inst(kLog, {dst(kT + 1), src(kT + 1)});
        inst(kMul, {dst(kT + 1), src(kT + 1), lf(2.2f)});
        inst(kExp, {dst(kT + 1), src(kT + 1)});
        inst(kMovC, {dst(kT + 2), src(kT + 5), src(kT + 1), src(kT + 2)});
        // Signed components (bits 20-23), range 255 or 65535 (bit 24).
        inst(kAnd, {dst(kT + 5), src(kT + 4, replicate(0)), imm4(1u << 20, 1u << 21, 1u << 22, 1u << 23)});
        inst(kAnd, {dst(kT + 4, 2), w, lu(1u << 24)});
        inst(kMovC, {dst(kT + 4, 2), one(kT + 4, 1), lf(65535.0f), lf(255.0f)});  // range
        inst(kAdd, {dst(kT + 4, 4), one(kT + 4, 1), lf(1.0f)});
        inst(kMul, {dst(kT + 4, 4), one(kT + 4, 2), lf(0.5f)});                   // half
        inst(kMul, {dst(kT + 1), src(kT + 2), src(kT + 4, replicate(1))});
        inst(kRoundNe, {dst(kT + 1), src(kT + 1)});                              // b
        inst(kGe, {dst(kT + 0), src(kT + 1), src(kT + 4, replicate(2))});        // b >= half
        inst(kAdd, {dst(kT + 4, 8), one(kT + 4, 1), lf(1.0f)});                   // range + 1
        inst(kAdd, {dst(kV), src(kT + 1), src(kT + 4, replicate(3)).neg()});      // b - range - 1
        inst(kMovC, {dst(kT + 1), src(kT + 0), src(kV), src(kT + 1)});
        inst(kAdd, {dst(kT + 4, 4), one(kT + 4, 2), lf(-1.0f)});                  // half - 1
        inst(kDiv, {dst(kT + 1), src(kT + 1), src(kT + 4, replicate(2))});
        inst(kMax, {dst(kT + 1), src(kT + 1), lf(-1.0f)});
        inst(kMovC, {dst(kT + 2), src(kT + 5), src(kT + 1), src(kT + 2)});
        // Component selects (3 bits each): 0-3 channel, 5 one, otherwise zero.
        inst(kUbfe, {dst(kT + 5), lu(3), imm4(0, 3, 6, 9), src(kT + 4, replicate(0))});
        mov(dst(kT + 1), lf(0.0f));
        inst(kIEq, {dst(kT + 0), src(kT + 5), lu(5)});
        inst(kMovC, {dst(kT + 1), src(kT + 0), lf(1.0f), src(kT + 1)});
        for (int c = 0; c < 4; ++c) {
            inst(kIEq, {dst(kT + 0), src(kT + 5), lu(uint32_t(c))});
            inst(kMovC, {dst(kT + 1), src(kT + 0), src(kT + 2, replicate(c)), src(kT + 1)});
        }
        mov(dst(kT + 2), src(kT + 1));
    }

    void emitExec(const CfInstruction& cf) {
        for (uint32_t n = 0; n < cf.execCount(); ++n) {
            const uint32_t slot = cf.execAddress() + n;
            if (slot >= program.slotCount()) {
                fail("instruction slot out of range");
                return;
            }
            if (cf.isFetch(n)) {
                const auto fetch = program.fetch(slot);
                if (fetch.predicated()) ifTrue(one(kState, 1), fetch.predicateCondition());
                switch (fetch.opcode()) {
                case FetchOpcode::TextureFetch: emitTextureFetch(fetch, false); break;
                case FetchOpcode::GetWeights: emitTextureFetch(fetch, true); break;
                case FetchOpcode::SetTexLod: case FetchOpcode::SetGradientsH: case FetchOpcode::SetGradientsV: break;
                case FetchOpcode::VertexFetch:
                    if (pixel) fail("vertex fetch in a pixel shader");
                    else emitVertexFetch(fetch);
                    break;
                default: fail("fetch opcode " + std::to_string(uint32_t(fetch.opcode()))); break;
                }
                if (fetch.predicated()) endIf();
            } else {
                emitAlu(program.alu(slot));
            }
        }
    }

    // BoolConstant(index) into kT+5.x (nonzero = set).
    Operand boolConstant(uint32_t index) {
        inst(kAnd, {dst(kT + 5, 1), cbOne(1, kBools + (index >> 7), int((index >> 5) & 3)), lu(1u << (index & 31))});
        return one(kT + 5, 0);
    }

    // Opens `if` for an exec's condition; returns whether it did.
    bool openExecCondition(const CfInstruction& cf) {
        switch (cf.opcode()) {
        case CfOpcode::CondExec: case CfOpcode::CondExecEnd:
            ifTrue(boolConstant(cf.boolAddress()), cf.condition());
            return true;
        case CfOpcode::CondPredExec: case CfOpcode::CondPredExecEnd:
        case CfOpcode::CondExecPredClean: case CfOpcode::CondExecPredCleanEnd:
            ifTrue(one(kState, 1), cf.condition());
            return true;
        default:
            return false;
        }
    }

    void execBlock(const CfInstruction& cf) {
        if (!cf.isExec()) return;
        const bool conditional = openExecCondition(cf);
        emitExec(cf);
        if (conditional) endIf();
    }

    // Jump/call condition (nonzero = taken) into kT+5.x.
    Operand jumpCondition(const CfInstruction& cf) {
        if (cf.forceCall()) {
            mov(dst(kT + 5, 1), lu(~0u));
        } else if (cf.predicatedJump()) {
            if (cf.condition()) mov(dst(kT + 5, 1), one(kState, 1));
            else inst(kIEq, {dst(kT + 5, 1), one(kState, 1), lu(0)});
        } else {
            boolConstant(cf.boolAddress());
            if (!cf.condition()) inst(kIEq, {dst(kT + 5, 1), one(kT + 5, 0), lu(0)});
        }
        return one(kT + 5, 0);
    }

    // ---- Control flow ----

    // LOLLIPOP_DXBC_STRUCTURED=0: forward jumps always use the pc-guarded chain (comparisons).
    static bool structuredAllowed() {
        static const bool allowed = [] {
            const char* value = std::getenv("LOLLIPOP_DXBC_STRUCTURED");
            return !value || value[0] != '0';
        }();
        return allowed;
    }

    bool needsStateMachine() const {
        for (const auto& cf : program.controlFlow) {
            const auto op = cf.opcode();
            if (op == CfOpcode::CondJmp || op == CfOpcode::CondCall || op == CfOpcode::Return ||
                op == CfOpcode::LoopStart || op == CfOpcode::LoopEnd)
                return true;
        }
        return false;
    }
    bool forwardJumpsOnly() const {
        for (size_t i = 0; i < program.controlFlow.size(); ++i) {
            const auto& cf = program.controlFlow[i];
            const auto op = cf.opcode();
            if (op == CfOpcode::CondCall || op == CfOpcode::Return || op == CfOpcode::LoopStart ||
                op == CfOpcode::LoopEnd)
                return false;
            if (op == CfOpcode::CondJmp && cf.jumpAddress() <= i) return false;
        }
        return true;
    }

    void emitLinear() {
        for (const auto& cf : program.controlFlow) {
            execBlock(cf);
            if (cf.isExec() && cf.isEnd()) break;
        }
    }

    const Operand pc = one(kFlow, 0);

    void emitForward() {
        const int end = int(program.controlFlow.size());
        mov(dst(kFlow, 1), li(0));
        for (int i = 0; i < end; ++i) {
            const auto& cf = program.controlFlow[size_t(i)];
            const int next = cf.isEnd() ? -1 : i + 1;
            inst(kIEq, {dst(kT + 4, 1), pc, li(i)});
            ifTrue(one(kT + 4, 0));
            if (cf.opcode() == CfOpcode::CondJmp) {
                inst(kMovC, {dst(kFlow, 1), jumpCondition(cf), li(int32_t(cf.jumpAddress())), li(next)});
            } else {
                execBlock(cf);
                mov(dst(kFlow, 1), li(next));
            }
            endIf();
        }
    }

    // Forward jumps whose skipped ranges nest (each jump lands at or before the end of every
    // range it sits in) become plain nested ifs: "jump from i to t" = "if (!taken) { i+1 .. t-1 }".
    // Smaller code than emitForward's pc-guarded chain; NVIDIA's cold compile of first-use
    // pixel shaders went from a median 78 to 64 ms (about 7% less driver work over a stage).
    bool structuredForward() const {
        const int end = int(program.controlFlow.size());
        std::vector<int> open;  // ends of the ranges still open, innermost last
        for (int i = 0; i < end; ++i) {
            while (!open.empty() && open.back() <= i) open.pop_back();
            const auto& cf = program.controlFlow[size_t(i)];
            if (cf.opcode() == CfOpcode::CondJmp) {
                if (cf.isEnd()) return false;
                const int target = (std::min)(int(cf.jumpAddress()), end);
                if (!open.empty() && target > open.back()) return false;  // ranges overlap
                if (target > i + 1) open.push_back(target);
            } else if (cf.isExec() && cf.isEnd()) {
                return open.empty();  // the program ends here: nothing may be pending
            }
        }
        return true;
    }

    void emitStructured() {
        const int end = int(program.controlFlow.size());
        std::vector<int> open;
        for (int i = 0; i < end; ++i) {
            while (!open.empty() && open.back() <= i) {
                open.pop_back();
                endIf();
            }
            const auto& cf = program.controlFlow[size_t(i)];
            if (cf.opcode() == CfOpcode::CondJmp) {
                const int target = (std::min)(int(cf.jumpAddress()), end);
                if (target <= i + 1) continue;  // jumps to the next block: nothing to skip
                ifTrue(jumpCondition(cf), false);  // runs the range when the jump is not taken
                open.push_back(target);
            } else {
                execBlock(cf);
                if (cf.isExec() && cf.isEnd()) break;
            }
        }
        while (!open.empty()) {
            open.pop_back();
            endIf();
        }
    }

    // x0[index]: x loop counter, y loop step, z call return address. The index is kFlow.y
    // (loop depth) or kT+4.z (min(call depth, 3)).
    Operand stack(uint32_t mask, uint32_t indexRegister, uint32_t indexComponent, bool asSource, int component = 0) {
        usesIndexableTemp = true;
        Operand o = asSource ? one(0, component) : dst(0, mask);
        o.type = kIndexableTemp;
        o.dimensions = 2;
        o.index[0] = 0;
        o.index[1] = 0;
        o.relative[1] = true;
        o.relativeRegister = indexRegister;
        o.relativeComponent = indexComponent;
        return o;
    }

    void emitStateMachine() {
        const int end = int(program.controlFlow.size());
        mov(dst(kFlow), li(0));
        for (uint32_t d = 0; d < 4; ++d) {
            Operand o = dst(0, 7);
            o.type = kIndexableTemp;
            o.dimensions = 2;
            o.index[1] = d;
            usesIndexableTemp = true;
            mov(o, li(0));
        }
        inst(kLoop, {});
        inst(kIGe, {dst(kT + 4, 1), one(kFlow, 3), li(65536)});
        inst(kILt, {dst(kT + 4, 2), pc, li(0)});
        inst(kOr, {dst(kT + 4, 1), one(kT + 4, 0), one(kT + 4, 1)});
        inst(kBreakC, {one(kT + 4, 0)}, kTestNonZero);
        inst(kSwitch, {pc});
        for (int i = 0; i < end; ++i) {
            const auto& cf = program.controlFlow[size_t(i)];
            const int next = cf.isEnd() ? -1 : i + 1;
            Operand label = lu(uint32_t(i));
            label.components = 1;
            inst(kCase, {label});
            switch (cf.opcode()) {
            case CfOpcode::LoopStart: {
                const uint32_t loop = cf.loopId();
                mov(dst(kT + 4, 1), cbOne(1, kLoops + (loop >> 2), int(loop & 3)));  // loop constant
                inst(kIAdd, {dst(kFlow, 2), one(kFlow, 1), li(1)});
                inst(kIMin, {dst(kFlow, 2), one(kFlow, 1), li(3)});
                inst(kAnd, {stack(1, kFlow, 1, false), one(kT + 4, 0), lu(0xFF)});
                inst(kUbfe, {dst(kT + 4, 2), lu(8), lu(16), one(kT + 4, 0)});
                inst(kIShl, {dst(kT + 4, 2), one(kT + 4, 1), lu(24)});
                inst(kIShr, {stack(2, kFlow, 1, false), one(kT + 4, 1), lu(24)});
                inst(kUbfe, {dst(kState, 8), lu(8), lu(8), one(kT + 4, 0)});
                inst(kIEq, {dst(kT + 4, 4), stack(0, kFlow, 1, true, 0), li(0)});
                inst(kMovC, {dst(kFlow, 1), one(kT + 4, 2), li(int32_t(cf.loopAddress())), li(next)});
                break;
            }
            case CfOpcode::LoopEnd:
                inst(kIAdd, {stack(1, kFlow, 1, false), stack(0, kFlow, 1, true, 0), li(-1)});
                inst(kIAdd, {dst(kState, 8), one(kState, 3), stack(0, kFlow, 1, true, 1)});
                inst(kILt, {dst(kT + 4, 1), li(0), stack(0, kFlow, 1, true, 0)});
                ifTrue(one(kT + 4, 0));
                mov(dst(kFlow, 1), li(int32_t(cf.loopAddress())));
                inst(kElse, {});
                inst(kIAdd, {dst(kFlow, 2), one(kFlow, 1), li(-1)});
                inst(kIMax, {dst(kFlow, 2), one(kFlow, 1), li(0)});
                mov(dst(kFlow, 1), li(next));
                endIf();
                break;
            case CfOpcode::CondJmp:
                inst(kMovC, {dst(kFlow, 1), jumpCondition(cf), li(int32_t(cf.jumpAddress())), li(next)});
                break;
            case CfOpcode::CondCall: {
                const Operand taken = jumpCondition(cf);
                ifTrue(taken);
                // callStack[min(callDepth, 3)] = next; callDepth += 1
                inst(kIMin, {dst(kT + 4, 4), one(kFlow, 2), li(3)});
                mov(stack(4, kT + 4, 2, false), li(next));
                inst(kIAdd, {dst(kFlow, 4), one(kFlow, 2), li(1)});
                mov(dst(kFlow, 1), li(int32_t(cf.jumpAddress())));
                inst(kElse, {});
                mov(dst(kFlow, 1), li(next));
                endIf();
                break;
            }
            case CfOpcode::Return:
                inst(kILt, {dst(kT + 4, 1), li(0), one(kFlow, 2)});
                ifTrue(one(kT + 4, 0));
                inst(kIAdd, {dst(kFlow, 4), one(kFlow, 2), li(-1)});
                inst(kIMin, {dst(kT + 4, 4), one(kFlow, 2), li(3)});
                mov(dst(kFlow, 1), stack(0, kT + 4, 2, true, 2));
                inst(kElse, {});
                mov(dst(kFlow, 1), li(-1));
                endIf();
                break;
            default:
                execBlock(cf);
                mov(dst(kFlow, 1), li(next));
                break;
            }
            inst(kBreak, {});
        }
        inst(kDefault, {});
        mov(dst(kFlow, 1), li(-1));
        inst(kBreak, {});
        inst(kEndSwitch, {});
        inst(kIAdd, {dst(kFlow, 8), one(kFlow, 3), li(1)});
        inst(kEndLoop, {});
    }

    // ---- Pixel prologue and epilogue ----

    void pixelEpilogue() {
        // Alpha test: 0 never, 1 <, 2 ==, 3 <=, 4 >, 5 !=, 6 >=, 7 always.
        const uint32_t f = kT, alpha = kT + 1, test = kT + 2;
        inst(kFToU, {dst(f, 1), cbOne(1, kAlphaTest, 0)});
        inst(kMul, {dst(alpha, 1), one(kColor, 3), lf(4096.0f)});
        inst(kRoundNe, {dst(alpha, 1), one(alpha, 0)});
        inst(kMul, {dst(alpha, 1), one(alpha, 0), lf(1.0f / 4096.0f)});
        const Operand a = one(alpha, 0), r = cbOne(1, kAlphaTest, 1);
        // test.x = f == 7
        inst(kIEq, {dst(test, 1), one(f, 0), lu(7)});
        auto term = [&](uint32_t function, uint32_t opcode, const Operand& x, const Operand& y) {
            inst(kIEq, {dst(test, 2), one(f, 0), lu(function)});
            inst(opcode, {dst(test, 4), x, y});
            inst(kAnd, {dst(test, 2), one(test, 1), one(test, 2)});
            inst(kOr, {dst(test, 1), one(test, 0), one(test, 1)});
        };
        term(1, kLt, a, r);
        term(2, kEq, a, r);
        term(3, kGe, r, a);
        term(4, kLt, r, a);
        term(5, kNe, a, r);
        term(6, kGe, a, r);
        inst(kDiscard, {one(test, 0)}, 0);  // discard_z
        // oC[t] *= exp2(g_colorExponent[t])
        inst(kExp, {dst(kT + 3), cb(1, kColorExponent)});
        for (int t = 0; t < 4; ++t) inst(kMul, {dst(kColor + t), src(kColor + t), src(kT + 3, replicate(t))});
        // 7e3 targets: oC0 = float4(clamp(xyz, 0, z), saturate(w)) when g_alphaTest.z > 0
        inst(kLt, {dst(kT + 4, 1), lf(0.0f), cbOne(1, kAlphaTest, 2)});
        inst(kMax, {dst(kT + 3, 7), src(kColor), lf(0.0f)});
        inst(kMin, {dst(kT + 3, 7), src(kT + 3), cb(1, kAlphaTest, replicate(2))});
        mov(dst(kT + 3, 8), one(kColor, 3), true);
        inst(kMovC, {dst(kColor), one(kT + 4, 0), src(kT + 3), src(kColor)});
        for (uint32_t t = 0; t < 4; ++t) mov(output(t), src(kColor + t));
        if (translated.info.writesDepth) {
            Operand depth;
            depth.type = kOutputDepth;
            depth.components = 1;
            depth.dimensions = 0;
            mov(depth, one(kDepth, 0));
        }
    }

    std::vector<uint32_t> pixelPrologue() {
        std::vector<uint32_t> body;
        body.swap(code);
        for (uint32_t n = 0; n < 64; ++n) {
            if (!usedTemp[n]) continue;
            if (n < 16) mov(dst(n), input(n + 1));
            else mov(dst(n), lf(0.0f));
        }
        // Param gen: one interpolator register receives the pixel position (x's sign = back face).
        inst(kLt, {dst(kT, 1), lf(0.0f), cbOne(1, kAlphaTest, 3)});
        ifTrue(one(kT, 0));
        inst(kMul, {dst(kT + 1, 3), input(0), cb(1, kPositionScale, replicate(3))});
        inst(kRoundNi, {dst(kT + 1, 3), src(kT + 1)});
        inst(kOr, {dst(kT + 1, 4), one(kT + 1, 0), lu(0x80000000u)});
        inst(kMovC, {dst(kT + 1, 1), inputOne(17, 0), one(kT + 1, 0), one(kT + 1, 2)});
        mov(dst(kT + 1, 0xC), lf(0.0f));
        inst(kFToU, {dst(kT + 2, 1), cbOne(1, kAlphaTest, 3)});
        inst(kIAdd, {dst(kT + 2, 1), one(kT + 2, 0), li(-1)});
        for (uint32_t n = 0; n < 16; ++n) {
            if (!usedTemp[n]) continue;
            inst(kIEq, {dst(kT + 3, 1), one(kT + 2, 0), lu(n)});
            inst(kMovC, {dst(n), one(kT + 3, 0), src(kT + 1), src(n)});
        }
        endIf();
        for (uint32_t t = 0; t < 4; ++t) mov(dst(kColor + t), lf(0.0f));
        mov(dst(kDepth), input(0, replicate(2)));
        mov(dst(kState), lu(0));
        std::vector<uint32_t> prologue;
        prologue.swap(code);
        code = std::move(body);
        return prologue;
    }

    // ---- Assembly ----

    std::vector<uint32_t> declarations() {
        std::vector<uint32_t> saved;
        saved.swap(code);
        inst(kDclGlobalFlags, {}, 1u << 11);  // refactoringAllowed
        {
            Operand o = cb(0, 256);
            code.push_back(kDclConstantBuffer | (relativeConstants ? 1u << 11 : 0u) | 4u << 24);
            o.encode(code);
            Operand shared = cb(1, kSharedRows);
            code.push_back(kDclConstantBuffer | 4u << 24);
            shared.encode(code);
            if (!pixel) {
                Operand clip = cb(2, kClipRows);
                code.push_back(kDclConstantBuffer | 4u << 24);
                clip.encode(code);
            }
        }
        for (uint32_t slot = 0; slot < textures.size(); ++slot) {
            Operand sampler;
            sampler.type = kSampler;
            sampler.components = 0;
            sampler.index[0] = slot;
            code.push_back(kDclSampler | 3u << 24);
            sampler.encode(code);
        }
        for (uint32_t slot = 0; slot < textures.size(); ++slot) {
            static const uint32_t kDimension[5] = {0, 2, 3, 5, 6};  // 1D, 2D, 3D, cube
            Operand resource;
            resource.type = kResource;
            resource.components = 0;
            resource.index[0] = slot + (pixel ? 0 : 8);
            code.push_back(kDclResource | kDimension[textures[slot].dimension] << 11 | 4u << 24);
            resource.encode(code);
            code.push_back(0x5555);  // float x4
        }
        if (pixel) pixelInputsOutputs();
        else vertexInputsOutputs();
        code.push_back(kDclTemps | 2u << 24);
        code.push_back(kTempCount);
        if (usesIndexableTemp) {
            code.push_back(kDclIndexableTemp | 4u << 24);
            code.push_back(0);
            code.push_back(4);
            code.push_back(4);
        }
        std::vector<uint32_t> result;
        result.swap(code);
        code = std::move(saved);
        return result;
    }

    void vertexInputsOutputs() {
        for (uint32_t n = 0; n < 2; ++n) {  // guestData, guestMemory
            Operand resource;
            resource.type = kResource;
            resource.components = 0;
            resource.index[0] = n;
            code.push_back(kDclResourceRaw | 3u << 24);
            resource.encode(code);
        }
        {
            Operand o = input(0);
            o.mode = 0;
            o.select = 0x1;
            code.push_back(kDclInputSgv | 4u << 24);
            o.encode(code);
            code.push_back(6);  // VERTEX_ID
        }
        code.push_back(kDclOutputSiv | 4u << 24);
        output(0).encode(code);
        code.push_back(1);  // POSITION
        for (uint32_t n = 1; n <= 16; ++n) {
            code.push_back(kDclOutput | 3u << 24);
            output(n).encode(code);
        }
        code.push_back(kDclOutputSiv | 4u << 24);
        output(17).encode(code);
        code.push_back(2);  // CLIP_DISTANCE
        code.push_back(kDclOutputSiv | 4u << 24);
        output(18, 0x3).encode(code);
        code.push_back(2);
    }

    void pixelInputsOutputs() {
        // v0: position (linear noperspective); v1-v16: interpolators; v17: front face.
        {
            Operand o = input(0);
            o.mode = 0;
            o.select = 0x7;
            code.push_back(kDclInputPSSiv | 4u << 11 | 4u << 24);
            o.encode(code);
            code.push_back(1);  // POSITION
        }
        for (uint32_t n = 0; n < 16; ++n) {
            if (!usedTemp[n]) continue;
            Operand o = input(n + 1);
            o.mode = 0;
            o.select = 0xF;
            code.push_back(kDclInputPS | 2u << 11 | 3u << 24);  // linear
            o.encode(code);
        }
        {
            Operand o = input(17);
            o.mode = 0;
            o.select = 0x1;
            code.push_back(kDclInputPSSgv | 1u << 11 | 4u << 24);  // constant
            o.encode(code);
            code.push_back(9);  // IS_FRONT_FACE
        }
        for (uint32_t t = 0; t < 4; ++t) {
            code.push_back(kDclOutput | 3u << 24);
            output(t).encode(code);
        }
        if (translated.info.writesDepth) {
            Operand depth;
            depth.type = kOutputDepth;
            depth.components = 1;
            depth.dimensions = 0;
            code.push_back(kDclOutput | 2u << 24);
            depth.encode(code);
        }
    }

    // ---- Vertex prologue and epilogue ----

    std::vector<uint32_t> vertexPrologue() {
        std::vector<uint32_t> body;
        body.swap(code);
        usedTemp[0] = true;
        for (uint32_t n = 0; n < 64; ++n)
            if (usedTemp[n]) mov(dst(n), lf(0.0f));
        vertexIndex();
        mov(dst(kPos), lf4(0.0f, 0.0f, 0.0f, 1.0f));
        for (uint32_t n = 0; n < 16; ++n) mov(dst(kOut + n), lf(0.0f));
        mov(dst(kState), lu(0));
        std::vector<uint32_t> prologue;
        prologue.swap(code);
        code = std::move(body);
        return prologue;
    }

    void vertexEpilogue() {
        // position = float4(oPos.xyz * g_positionScale.xyz + g_positionOffset.xyz * oPos.w, oPos.w)
        inst(kMul, {dst(kT, 7), src(kPos), cb(1, kPositionScale)});
        inst(kMul, {dst(kT + 1, 7), cb(1, kPositionScale + 1), src(kPos, replicate(3))});
        inst(kAdd, {dst(kT, 7), src(kT), src(kT + 1)});
        mov(dst(kT, 8), one(kPos, 3));
        mov(output(0), src(kT));
        for (uint32_t n = 0; n < 16; ++n) mov(output(n + 1), src(kOut + n));
        // clip[u] = (g_clip.x >> u) & 1 ? dot(oPos, g_clipPlanes[u]) : 1.0
        for (uint32_t u = 0; u < 6; ++u) {
            const uint32_t reg = u < 4 ? kT + 2 : kT + 3, c = u & 3;
            inst(kDp4, {dst(kT + 4, 1), src(kPos), cb(2, u)});
            inst(kAnd, {dst(kT + 4, 2), cbOne(2, 6, 0), lu(1u << u)});
            inst(kMovC, {dst(reg, 1u << c), one(kT + 4, 1), one(kT + 4, 0), lf(1.0f)});
        }
        mov(output(17), src(kT + 2));
        mov(output(18, 0x3), src(kT + 3));
    }

    DxbcShader run() {
        DxbcShader out;
        if (!translated.error.empty()) {
            out.error = "translation: " + translated.error;
            return out;
        }
        if (!needsStateMachine()) emitLinear(), out.shape = "linear";
        else if (forwardJumpsOnly() && structuredForward() && structuredAllowed()) emitStructured(), out.shape = "structured";
        else if (forwardJumpsOnly()) emitForward(), out.shape = "forward";
        else emitStateMachine(), out.shape = "state machine";
        if (pixel) pixelEpilogue();
        else vertexEpilogue();
        inst(kRet, {});
        const std::vector<uint32_t> prologue = pixel ? pixelPrologue() : vertexPrologue();
        if (!error.empty()) {
            out.error = error;
            return out;
        }
        // The bindings must be the HLSL translation's, slot for slot.
        bool same = textures.size() == translated.info.textures.size();
        for (size_t i = 0; same && i < textures.size(); ++i)
            same = textures[i].fetchConstant == translated.info.textures[i].fetchConstant &&
                   textures[i].dimension == translated.info.textures[i].dimension &&
                   textures[i].filters == translated.info.textures[i].filters;
        if (!same) {
            out.error = "texture bindings differ from the HLSL translation";
            return out;
        }
        if (!pixel && vertexConstants != translated.info.vertexFetchConstants) {
            out.error = "vertex bindings differ from the HLSL translation";
            return out;
        }
        std::vector<uint32_t> shex = {pixel ? 0x50u /* ps_5_0 */ : 0x10050u /* vs_5_0 */, 0};
        const auto decl = declarations();
        shex.insert(shex.end(), decl.begin(), decl.end());
        // LOLLIPOP_DRIVER_NONCE=N (measurements): N nops make every shader new to the display
        // driver's own disk cache, so cold first-use compiles can be measured repeatedly.
        static const uint32_t nonce = [] {
            const char* value = std::getenv("LOLLIPOP_DRIVER_NONCE");
            return value ? uint32_t(std::strtoul(value, nullptr, 10)) : 0u;
        }();
        shex.insert(shex.end(), nonce, 58u /* nop */ | (1u << 24));
        shex.insert(shex.end(), prologue.begin(), prologue.end());
        shex.insert(shex.end(), code.begin(), code.end());
        shex[1] = uint32_t(shex.size());

        std::vector<Element> inputs, outputs;
        if (pixel) {
            inputs.push_back({"SV_Position", 0, 1, 3, 0, 0xF, 0x7});
            for (uint32_t n = 0; n < 16; ++n)
                inputs.push_back({"TEXCOORD", n, 0, 3, n + 1, 0xF, uint8_t(usedTemp[n] ? 0xF : 0)});
            inputs.push_back({"SV_IsFrontFace", 0, 9, 1, 17, 0x1, 0x1});
            for (uint32_t t = 0; t < 4; ++t) outputs.push_back({"SV_Target", t, 0, 3, t, 0xF, 0});
            if (translated.info.writesDepth) outputs.push_back({"SV_Depth", 0, 0, 3, 0xFFFFFFFF, 0x1, 0xE});
        } else {
            inputs.push_back({"SV_VertexID", 0, 6, 1, 0, 0x1, 0x1});
            outputs.push_back({"SV_Position", 0, 1, 3, 0, 0xF, 0});
            for (uint32_t n = 0; n < 16; ++n) outputs.push_back({"TEXCOORD", n, 0, 3, n + 1, 0xF, 0});
            outputs.push_back({"SV_ClipDistance", 0, 2, 3, 17, 0xF, 0});
            outputs.push_back({"SV_ClipDistance", 1, 2, 3, 18, 0x3, 0xC});
        }
        out.code = container({{fourcc("ISGN"), signature(inputs)},
                              {fourcc("OSGN"), signature(outputs)},
                              {fourcc("SHEX"), std::move(shex)}});
        return out;
    }
};

}  // namespace

std::vector<uint32_t> withNops(const void* container, size_t bytes, uint32_t nops) {
    std::vector<uint32_t> in(bytes / 4);
    std::memcpy(in.data(), container, in.size() * 4);
    if (in.size() < 8 || nops == 0) return in;
    const uint32_t chunks = in[7];
    for (uint32_t c = 0; c < chunks; ++c) {
        const uint32_t at = in[8 + c] / 4;
        if (in[at] != fourcc("SHEX") && in[at] != fourcc("SHDR")) continue;
        const uint32_t end = at + 2 + in[at + 1] / 4;  // one past the chunk's data
        if (in[end - 1] != (62u | (1u << 24))) return in;  // no final ret: leave it alone
        in.insert(in.begin() + (end - 1), nops, 58u | (1u << 24));
        in[at + 1] += nops * 4;      // chunk size
        in[at + 2 + 1] += nops;      // program length in tokens
        for (uint32_t k = 0; k < chunks; ++k)
            if (in[8 + k] / 4 > at) in[8 + k] += nops * 4;
        in[6] = uint32_t(in.size() * 4);
        writeDxbcChecksum(in);
        return in;
    }
    return in;
}

void writeDxbcChecksum(std::vector<uint32_t>& blob) {
    const auto* data = reinterpret_cast<const uint8_t*>(blob.data()) + 20;
    const uint32_t length = uint32_t(blob.size() * 4 - 20);
    uint32_t h[4] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476};
    const uint32_t full = length & ~63u, rest = length & 63u, bits = length * 8;
    for (uint32_t i = 0; i < full; i += 64) md5Block(h, data + i);
    uint8_t block[64];
    const uint32_t last = (bits >> 2) | 1;
    if (rest >= 56) {
        std::memset(block, 0, 64);
        std::memcpy(block, data + full, rest);
        block[rest] = 0x80;
        md5Block(h, block);
        std::memset(block, 0, 64);
        std::memcpy(block, &bits, 4);
        std::memcpy(block + 60, &last, 4);
        md5Block(h, block);
    } else {
        std::memset(block, 0, 64);
        std::memcpy(block, &bits, 4);
        std::memcpy(block + 4, data + full, rest);
        block[4 + rest] = 0x80;
        std::memcpy(block + 60, &last, 4);
        md5Block(h, block);
    }
    std::memcpy(&blob[1], h, 16);
}

DxbcShader emitDxbc(const Program& program, const TranslatedShader& translated, const TranslateOptions& options) {
    if (options.vertexTemplate) return {{}, "vertex templates are not emitted"};
    Emitter emitter(program, translated);
    return emitter.run();
}

}  // namespace lc::xenos
