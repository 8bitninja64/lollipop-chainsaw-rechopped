// Execute translated vertex fetches through a compute harness on D3D11 WARP.
// Fractional indices model four corners sharing one UE3 particle record.
#include "../runtime/gpu/xenos/translator.h"
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <cstdio>
using Microsoft::WRL::ComPtr;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL line %d\n", __LINE__); return 1; } } while (0)
int main() {
 ComPtr<ID3D11Device> device; ComPtr<ID3D11DeviceContext> context;
 CHECK(SUCCEEDED(D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_WARP,nullptr,0,nullptr,0,D3D11_SDK_VERSION,&device,nullptr,&context)));
 for (bool rounded : {false,true}) {
  lc::xenos::Program p; p.type=lc::xenos::ShaderType::Vertex;
  // Full fetch reads record.x. Mini fetch must reuse its index, stride and constant,
  // ignoring its encoded source r1 (which the full fetch overwrites), stride 0 and constant 7.
  p.words={(1u<<19)|(1u<<12), 0xFF8u|(36u<<16)|(uint32_t(rounded)<<15), 2,
           (1u<<19)|(2u<<12)|(1u<<5)|(7u<<20),0xFF8u|(36u<<16)|(1u<<30),1u<<8};
  p.controlFlow.push_back({(2ull<<44)|(2ull<<12)|(5ull<<16)});
  auto t=lc::xenos::translate(p); CHECK(t.error.empty());
  CHECK(t.info.vertexFetchConstants.size()==1);
  CHECK(t.info.vertexStreams[0].minStride==2 && t.info.vertexStreams[0].maxStride==2);
  auto replace=[&](const std::string& from,const std::string& to){auto at=t.hlsl.find(from);if(at==std::string::npos)return false;t.hlsl.replace(at,from.size(),to);return true;};
  CHECK(replace("VertexOutput main(uint vertexId : SV_VertexID) {","RWStructuredBuffer<float2> observed : register(u0);\n[numthreads(8,1,1)] void main(uint3 id : SV_DispatchThreadID) { uint vertexId = id.x;"));
  // Statically indexed temporaries are separate variables (r0, r1, ...).
  CHECK(replace("r0.x = float(vertexIndex + g_draw.y);","r0.x = float(vertexId) * 0.25;"));
  CHECK(replace("return output;","observed[vertexId] = float2(r1.x,r2.x);"));
  ComPtr<ID3DBlob> code,error;
  HRESULT hr=D3DCompile(t.hlsl.data(),t.hlsl.size(),nullptr,nullptr,nullptr,"main","cs_5_0",D3DCOMPILE_OPTIMIZATION_LEVEL1,0,&code,&error);
  if(FAILED(hr) && error) std::puts((const char*)error->GetBufferPointer());
  CHECK(SUCCEEDED(hr));
  ComPtr<ID3D11ComputeShader> shader;CHECK(SUCCEEDED(device->CreateComputeShader(code->GetBufferPointer(),code->GetBufferSize(),nullptr,&shader)));
  const float records[]={10,11,20,21,30,31};
  D3D11_BUFFER_DESC bd{};bd.ByteWidth=sizeof(records);bd.Usage=D3D11_USAGE_IMMUTABLE;bd.BindFlags=D3D11_BIND_SHADER_RESOURCE;bd.MiscFlags=D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
  D3D11_SUBRESOURCE_DATA initial{records,0,0};ComPtr<ID3D11Buffer> input;
  CHECK(SUCCEEDED(device->CreateBuffer(&bd,&initial,&input)));
  D3D11_SHADER_RESOURCE_VIEW_DESC sd{};sd.Format=DXGI_FORMAT_R32_TYPELESS;sd.ViewDimension=D3D11_SRV_DIMENSION_BUFFEREX;sd.BufferEx.NumElements=6;sd.BufferEx.Flags=D3D11_BUFFEREX_SRV_FLAG_RAW;
  ComPtr<ID3D11ShaderResourceView> srv;CHECK(SUCCEEDED(device->CreateShaderResourceView(input.Get(),&sd,&srv)));
  bd={};bd.ByteWidth=944;bd.Usage=D3D11_USAGE_IMMUTABLE;bd.BindFlags=D3D11_BIND_CONSTANT_BUFFER;uint32_t shared[236]{};initial.pSysMem=shared;
  ComPtr<ID3D11Buffer> cb;CHECK(SUCCEEDED(device->CreateBuffer(&bd,&initial,&cb)));
  bd={};bd.ByteWidth=64;bd.Usage=D3D11_USAGE_DEFAULT;bd.BindFlags=D3D11_BIND_UNORDERED_ACCESS;bd.MiscFlags=D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;bd.StructureByteStride=8;
  ComPtr<ID3D11Buffer> result,staging;CHECK(SUCCEEDED(device->CreateBuffer(&bd,nullptr,&result)));
  ComPtr<ID3D11UnorderedAccessView> uav;CHECK(SUCCEEDED(device->CreateUnorderedAccessView(result.Get(),nullptr,&uav)));
  bd.Usage=D3D11_USAGE_STAGING;bd.BindFlags=bd.MiscFlags=bd.StructureByteStride=0;bd.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
  CHECK(SUCCEEDED(device->CreateBuffer(&bd,nullptr,&staging)));
  auto* in=srv.Get();auto* out=uav.Get();auto* constants=cb.Get();
  context->CSSetShader(shader.Get(),nullptr,0);context->CSSetShaderResources(0,1,&in);context->CSSetConstantBuffers(1,1,&constants);context->CSSetUnorderedAccessViews(0,1,&out,nullptr);
  context->Dispatch(1,1,1);context->CopyResource(staging.Get(),result.Get());
  D3D11_MAPPED_SUBRESOURCE map{};CHECK(SUCCEEDED(context->Map(staging.Get(),0,D3D11_MAP_READ,0,&map)));
  bool valid=true;auto* values=(const float*)map.pData;
  for(unsigned i=0;i<8;++i){unsigned record=(i+(rounded?2:0))/4;valid &= values[i*2]==records[record*2] && values[i*2+1]==records[record*2+1];}
  context->Unmap(staging.Get(),0);CHECK(valid);
  std::printf("PASS: %s indices and mini-fetch address reuse\n",rounded?"rounded":"floored");
 }
}
