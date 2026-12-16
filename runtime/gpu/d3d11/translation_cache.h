#pragma once
#include "../xenos/translator.h"
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string_view>

namespace lc::gpu {
// Disposable local cache, never an authority for guest code. Validate the exact
// microcode, translator fingerprint, stage, schema and complete payload before use.
namespace translation_cache {
inline constexpr size_t maxBytes = 16 * 1024 * 1024;
inline uint64_t checksum(std::string_view bytes) {
    uint64_t h = 1469598103934665603ull;
    for (unsigned char c : bytes) h = (h ^ c) * 1099511628211ull;
    return h;
}
inline void put(std::string& bytes, uint32_t value) {
    for (unsigned i=0; i<4; ++i) bytes.push_back(char(value >> (i*8)));
}
inline void put(std::string& bytes, std::string_view value) {
    put(bytes,uint32_t(value.size())); bytes.append(value);
}
struct Reader {
    std::string_view bytes;
    size_t at=0;
    bool ok=true;
    uint32_t word() {
        if (bytes.size()-at<4) { ok=false; return 0; }
        uint32_t v=0;
        for(unsigned i=0;i<4;++i) v|=uint32_t(uint8_t(bytes[at++]))<<(i*8);
        return v;
    }
    uint32_t count(uint32_t maximum) {
        uint32_t n=word(); if(n>maximum) { ok=false; return 0; } return n;
    }
    std::string text() {
        uint32_t n=count(uint32_t(maxBytes));
        if(n>bytes.size()-at) { ok=false; return {}; }
        std::string result(bytes.substr(at,n)); at+=n; return result;
    }
};
}

inline bool loadTranslation(const std::filesystem::path& path, std::string_view fingerprint,
                            xenos::ShaderType type, const std::vector<uint32_t>& words,
                            xenos::TranslatedShader& result) {
    using namespace translation_cache;
    std::ifstream file(path,std::ios::binary|std::ios::ate);
    if(!file) return false;
    const auto length=file.tellg();
    if(length<12 || length>std::streamoff(maxBytes)) return false;
    std::string bytes(size_t(length),'\0'); file.seekg(0);
    if(!file.read(bytes.data(),length)) return false;
    Reader r{bytes};
    const uint64_t low=r.word(), high=r.word();
    if((low|(high<<32))!=checksum(std::string_view(bytes).substr(8))) return false;
    if(r.word()!=1 || r.text()!=fingerprint || r.word()!=uint32_t(type)) return false;
    const auto count=r.count(65536);
    if(count!=words.size()) return false;
    for(uint32_t w:words) if(r.word()!=w) return false;
    xenos::TranslatedShader parsed;
    auto& info=parsed.info;
    for(uint32_t n=r.count(32); n; --n) info.vertexFetchConstants.push_back(r.word());
    for(uint32_t n=r.count(32); n; --n) {
        xenos::ShaderInfo::VertexStream stream;
        const auto direct=r.word(); if(direct>1) return false;
        stream.direct=direct!=0; stream.minStride=r.word(); stream.maxStride=r.word();
        stream.minOffset=r.word(); stream.maxEnd=r.word(); info.vertexStreams.push_back(stream);
    }
    for(uint32_t n=r.count(32); n; --n) {
        xenos::ShaderInfo::Texture t{r.word(),r.word(),r.word()};
        if(t.fetchConstant>=32 || t.dimension<1 || t.dimension>4 || t.filters>63) return false;
        info.textures.push_back(t);
    }
    const auto flags=r.word(); if(flags&~7u) return false;
    info.writesDepth=flags&1; info.usesKill=flags&2; info.memexport=flags&4;
    // Bits 8-16: 256 - constantsRead (files from before the field read as all 256).
    const auto targets=r.word(); if(targets&~0x1FF0Fu || (targets>>8)>256) return false;
    info.colorTargetMask=targets&15; info.constantsRead=256-(targets>>8);
    parsed.hlsl=r.text(); parsed.error=r.text();
    if(!r.ok || r.at!=bytes.size() || parsed.hlsl.empty() ||
       info.vertexStreams.size()!=info.vertexFetchConstants.size()) return false;
    for(auto slot:info.vertexFetchConstants) if(slot>=96) return false;
    result=std::move(parsed);
    return true;
}

// Microcode stored in a cache file (for preloading at start; build() validates the rest).
inline bool readTranslationWords(const std::filesystem::path& path, std::string_view fingerprint,
                                 xenos::ShaderType type, std::vector<uint32_t>& words) {
    using namespace translation_cache;
    std::ifstream file(path,std::ios::binary|std::ios::ate);
    if(!file) return false;
    const auto length=file.tellg();
    if(length<12 || length>std::streamoff(maxBytes)) return false;
    std::string bytes(size_t(length),'\0'); file.seekg(0);
    if(!file.read(bytes.data(),length)) return false;
    Reader r{bytes};
    const uint64_t low=r.word(), high=r.word();
    if((low|(high<<32))!=checksum(std::string_view(bytes).substr(8))) return false;
    if(r.word()!=1 || r.text()!=fingerprint || r.word()!=uint32_t(type)) return false;
    const auto count=r.count(65536);
    words.resize(count);
    for(auto& w:words) w=r.word();
    return r.ok && count;
}

inline void saveTranslation(const std::filesystem::path& path, std::string_view fingerprint,
                            xenos::ShaderType type, const std::vector<uint32_t>& words,
                            const xenos::TranslatedShader& shader) {
    using namespace translation_cache;
    std::string bytes(8,'\0'); put(bytes,1); put(bytes,fingerprint); put(bytes,uint32_t(type));
    put(bytes,uint32_t(words.size())); for(auto word:words) put(bytes,word);
    const auto& info=shader.info;
    put(bytes,uint32_t(info.vertexFetchConstants.size())); for(auto v:info.vertexFetchConstants) put(bytes,v);
    put(bytes,uint32_t(info.vertexStreams.size()));
    for(const auto& s:info.vertexStreams) {
        put(bytes,s.direct?1u:0u); put(bytes,s.minStride); put(bytes,s.maxStride);
        put(bytes,s.minOffset); put(bytes,s.maxEnd);
    }
    put(bytes,uint32_t(info.textures.size()));
    for(const auto& t:info.textures) { put(bytes,t.fetchConstant); put(bytes,t.dimension); put(bytes,t.filters); }
    put(bytes,uint32_t(info.writesDepth)|(uint32_t(info.usesKill)<<1)|(uint32_t(info.memexport)<<2));
    put(bytes,info.colorTargetMask|((256-(std::min)(info.constantsRead,256u))<<8)); put(bytes,shader.hlsl); put(bytes,shader.error);
    if(bytes.size()>maxBytes) return;
    const auto digest=checksum(std::string_view(bytes).substr(8));
    for(unsigned i=0;i<8;++i) bytes[i]=char(digest>>(8*i));
    // A truncated/concurrently written file fails checksum/length validation and
    // is regenerated. A cache write failure never prevents rendering.
    std::ofstream file(path,std::ios::binary|std::ios::trunc);
    if(file) file.write(bytes.data(),std::streamsize(bytes.size()));
}
}
