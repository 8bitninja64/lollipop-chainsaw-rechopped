// Optional argument: locally captured HLSL exhibiting FXC X8000 (not distributed).
#include "../runtime/gpu/d3d11/shader_compile.h"
#include <d3d11.h>
#include <fstream>
#include <string>
#include <cstdio>
#include <wrl/client.h>
using Microsoft::WRL::ComPtr;
#define CHECK(x) do { if (!(x)) { printf("FAIL %d\n", __LINE__); return 1; } } while(0)
int main(int argc, char** argv) {
    ComPtr<ID3DBlob> code, errors; bool recovered = false;
    const char* valid="float4 main():SV_Target { return float4(1,0,0,1); }";
    CHECK(SUCCEEDED(lc::gpu::compileShader(valid,strlen(valid),"ps_5_0",0,&code,&errors,recovered)) && !recovered);
    code.Reset(); errors.Reset();
    CHECK(FAILED(lc::gpu::compileShader("syntax error",12,"ps_5_0",0,&code,&errors,recovered)) && !recovered);
    if (argc>1) {
        std::ifstream f(argv[1]); std::string source((std::istreambuf_iterator<char>(f)),{}); CHECK(!source.empty());
        code.Reset(); errors.Reset();
        CHECK(FAILED(D3DCompile(source.data(),source.size(),nullptr,nullptr,nullptr,"main","ps_5_0",0,0,&code,&errors)));
        code.Reset(); errors.Reset();
        CHECK(SUCCEEDED(lc::gpu::compileShader(source.data(),source.size(),"ps_5_0",0,&code,&errors,recovered)) && recovered);
        ComPtr<ID3D11Device> device;
        CHECK(SUCCEEDED(D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_WARP,nullptr,0,nullptr,0,D3D11_SDK_VERSION,&device,nullptr,nullptr)));
        ComPtr<ID3D11PixelShader> shader;
        CHECK(SUCCEEDED(device->CreatePixelShader(code->GetBufferPointer(),code->GetBufferSize(),nullptr,&shader)));
        puts("PASS: captured X8000 shader recovered and accepted by D3D11");
    }
    puts("PASS: normal compilation and syntax-error rejection");
}
