#pragma once
#include <d3dcompiler.h>
#include <cstring>

namespace lc::gpu {
// FXC can emit invalid DXBC for otherwise valid translated HLSL. Retry only an
// internal compiler error; syntax/translation errors must remain visible.
inline HRESULT compileShader(const char* source, size_t size, const char* profile, UINT flags,
                             ID3DBlob** code, ID3DBlob** errors, bool& recovered) {
    recovered = false;
    HRESULT result = D3DCompile(source, size, nullptr, nullptr, nullptr, "main", profile, flags, 0, code, errors);
    if (FAILED(result) && !(flags & D3DCOMPILE_SKIP_OPTIMIZATION) && *errors &&
        std::strstr(static_cast<const char*>((*errors)->GetBufferPointer()), "X8000:")) {
        if (*code) { (*code)->Release(); *code = nullptr; }
        (*errors)->Release(); *errors = nullptr;
        flags = (flags & ~(D3DCOMPILE_OPTIMIZATION_LEVEL0 | D3DCOMPILE_OPTIMIZATION_LEVEL3)) | D3DCOMPILE_SKIP_OPTIMIZATION;
        result = D3DCompile(source, size, nullptr, nullptr, nullptr, "main", profile, flags, 0, code, errors);
        recovered = SUCCEEDED(result);
    }
    return result;
}
}
