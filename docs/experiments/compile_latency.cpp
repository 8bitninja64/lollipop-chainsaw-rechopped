#include <d3dcompiler.h>
#include <chrono>
#include <fstream>
#include <iterator>
#include <cstdio>
#include <string>
int main(int argc,char** argv){ if(argc!=2)return 2; std::ifstream f(argv[1]);std::string s((std::istreambuf_iterator<char>(f)),{});if(s.empty())return 3;
for(UINT flag:{UINT(D3DCOMPILE_OPTIMIZATION_LEVEL1),UINT(D3DCOMPILE_OPTIMIZATION_LEVEL0),UINT(D3DCOMPILE_SKIP_OPTIMIZATION)}){ID3DBlob *b=nullptr,*e=nullptr;auto t=std::chrono::steady_clock::now();auto hr=D3DCompile(s.data(),s.size(),nullptr,nullptr,nullptr,"main","ps_5_0",flag,0,&b,&e);printf("flags %u HRESULT %08X time %.2f ms bytes %zu\n",flag,unsigned(hr),std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-t).count(),b?b->GetBufferSize():0);if(e){printf("%s\n",(char*)e->GetBufferPointer());e->Release();}if(b)b->Release();}}
