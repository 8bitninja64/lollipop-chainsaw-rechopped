#pragma once
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <map>

namespace lc::gpu {
// ClearDepthStencilView ignores scissor rectangles and stencil write masks.
// XDK draw-based clears must preserve both, including other shadow-atlas cells.
// Like the backend's copy passes, this helper invalidates bound graphics state.
class DepthStencilClear {
    Microsoft::WRL::ComPtr<ID3D11VertexShader> vertex;
    Microsoft::WRL::ComPtr<ID3D11RasterizerState> raster;
    std::map<unsigned, Microsoft::WRL::ComPtr<ID3D11DepthStencilState>> states;
public:
    bool draw(ID3D11Device* device, ID3D11DeviceContext* context,
              ID3D11DepthStencilView* target, UINT width, UINT height,
              D3D11_RECT rect, UINT flags, float depth, UINT8 stencil, UINT8 mask) {
        if (!flags || rect.right <= rect.left || rect.bottom <= rect.top) return true;
        if (!vertex) {
            static constexpr char source[] =
                "float4 main(uint id:SV_VertexID):SV_Position {"
                "float2 uv=float2((id<<1)&2,id&2);"
                "return float4(uv*float2(2,-2)+float2(-1,1),0,1);}";
            Microsoft::WRL::ComPtr<ID3DBlob> code, errors;
            if (FAILED(D3DCompile(source, sizeof(source), nullptr, nullptr, nullptr,
                                 "main", "vs_5_0", 0, 0, &code, &errors))) return false;
            if (FAILED(device->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(),
                                                  nullptr, &vertex))) return false;
        }
        if (!raster) {
            D3D11_RASTERIZER_DESC desc{};
            desc.FillMode = D3D11_FILL_SOLID;
            desc.CullMode = D3D11_CULL_NONE;
            desc.ScissorEnable = TRUE;
            desc.DepthClipEnable = TRUE;
            if (FAILED(device->CreateRasterizerState(&desc, &raster))) return false;
        }
        auto& state = states[flags | (UINT(mask) << 8)];
        if (!state) {
            D3D11_DEPTH_STENCIL_DESC desc{};
            desc.DepthEnable = (flags & D3D11_CLEAR_DEPTH) != 0;
            desc.DepthWriteMask = desc.DepthEnable ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
            desc.DepthFunc = D3D11_COMPARISON_ALWAYS;
            desc.StencilEnable = (flags & D3D11_CLEAR_STENCIL) != 0;
            desc.StencilReadMask = 255;
            desc.StencilWriteMask = mask;
            desc.FrontFace.StencilFunc = D3D11_COMPARISON_ALWAYS;
            desc.FrontFace.StencilFailOp = desc.FrontFace.StencilDepthFailOp = D3D11_STENCIL_OP_KEEP;
            desc.FrontFace.StencilPassOp = D3D11_STENCIL_OP_REPLACE;
            desc.BackFace = desc.FrontFace;
            if (FAILED(device->CreateDepthStencilState(&desc, &state))) return false;
        }
        const D3D11_VIEWPORT viewport{0, 0, float(width), float(height), depth, depth};
        context->OMSetRenderTargets(0, nullptr, target);
        context->OMSetDepthStencilState(state.Get(), stencil);
        context->OMSetBlendState(nullptr, nullptr, ~0u);
        context->RSSetState(raster.Get());
        context->RSSetScissorRects(1, &rect);
        context->RSSetViewports(1, &viewport);
        context->IASetInputLayout(nullptr);
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context->VSSetShader(vertex.Get(), nullptr, 0);
        context->GSSetShader(nullptr, nullptr, 0);
        context->PSSetShader(nullptr, nullptr, 0);
        context->Draw(3, 0);
        return true;
    }
};
}
