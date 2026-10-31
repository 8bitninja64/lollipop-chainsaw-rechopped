#include "../runtime/gpu/d3d11/translation_cache.h"
#include <cstdio>
using namespace lc;
#define CHECK(x) do { if(!(x)) { printf("FAIL line %d\n",__LINE__); return 1; } } while(0)
int main() {
    const std::filesystem::path path="build/astra-audit/translation-cache-test.bin";
    const std::vector<uint32_t> words{0x12345678,0xabcdef01,0};
    xenos::TranslatedShader source;
    source.hlsl="float4 main():SV_Target { return float4(1,0,0,1); }";
    source.error="synthetic diagnostic";
    source.info.vertexFetchConstants={2,9};
    source.info.vertexStreams={{true,4,8,1,5},{false,0xffffffffu,0,0xffffffffu,0}};
    source.info.textures={{0,2,63},{31,4,0}};
    source.info.writesDepth=source.info.usesKill=source.info.memexport=true;
    source.info.colorTargetMask=15;
    gpu::saveTranslation(path,"translator-v1",xenos::ShaderType::Vertex,words,source);
    xenos::TranslatedShader loaded;
    CHECK(gpu::loadTranslation(path,"translator-v1",xenos::ShaderType::Vertex,words,loaded));
    CHECK(loaded.hlsl==source.hlsl && loaded.error==source.error);
    CHECK(loaded.info.vertexFetchConstants==source.info.vertexFetchConstants);
    CHECK(loaded.info.vertexStreams[0].direct && loaded.info.vertexStreams[0].minStride==4);
    CHECK(loaded.info.vertexStreams[0].maxStride==8 && loaded.info.vertexStreams[0].minOffset==1);
    CHECK(loaded.info.vertexStreams[0].maxEnd==5 && !loaded.info.vertexStreams[1].direct);
    CHECK(loaded.info.vertexStreams[1].minStride==0xffffffffu);
    CHECK(loaded.info.textures[1].fetchConstant==31 && loaded.info.textures[1].dimension==4);
    CHECK(loaded.info.textures[0].filters==63 && loaded.info.textures[1].filters==0);
    CHECK(loaded.info.writesDepth && loaded.info.usesKill && loaded.info.memexport && loaded.info.colorTargetMask==15);
    CHECK(!gpu::loadTranslation(path,"translator-v2",xenos::ShaderType::Vertex,words,loaded));
    CHECK(!gpu::loadTranslation(path,"translator-v1",xenos::ShaderType::Pixel,words,loaded));
    auto modified=words; modified[0]^=1;
    CHECK(!gpu::loadTranslation(path,"translator-v1",xenos::ShaderType::Vertex,modified,loaded));
    CHECK(loaded.hlsl==source.hlsl); // Rejected entries must not mutate the caller.
    {
        std::fstream file(path,std::ios::in|std::ios::out|std::ios::binary);
        file.seekp(-1,std::ios::end); file.put('!');
    }
    CHECK(!gpu::loadTranslation(path,"translator-v1",xenos::ShaderType::Vertex,words,loaded));
    gpu::saveTranslation(path,"translator-v1",xenos::ShaderType::Vertex,words,source);
    std::filesystem::resize_file(path,10);
    CHECK(!gpu::loadTranslation(path,"translator-v1",xenos::ShaderType::Vertex,words,loaded));
    // Valid checksum but oversized collection count: bounds must still reject it.
    std::string malformed(8,'\0'); gpu::translation_cache::put(malformed,1);
    gpu::translation_cache::put(malformed,"translator-v1");
    gpu::translation_cache::put(malformed,uint32_t(xenos::ShaderType::Vertex));
    gpu::translation_cache::put(malformed,0xffffffffu);
    auto hash=gpu::translation_cache::checksum(std::string_view(malformed).substr(8));
    for(unsigned i=0;i<8;++i) malformed[i]=char(hash>>(i*8));
    { std::ofstream file(path,std::ios::binary); file.write(malformed.data(),malformed.size()); }
    CHECK(!gpu::loadTranslation(path,"translator-v1",xenos::ShaderType::Vertex,words,loaded));
    puts("PASS: translation metadata roundtrip, fingerprint/stage/microcode invalidation, corruption, truncation and bounded parsing");
}
