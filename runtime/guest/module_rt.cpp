// Compiled into the game module (lollipop_game.dll) with the generated code: the services
// the generated code calls, forwarded to the runtime, and the module's entry point.
#include "ppc_context.h"
#include "module_abi.h"

#include <cstdlib>

namespace {
const lc::RuntimeApi* g_api = nullptr;
}  // namespace

[[noreturn]] void PPCRecompFailure(const PPCContext& ctx, uint32_t address, const char* reason) {
    g_api->recompFailure(ctx, address, reason);
    std::abort();
}

uint64_t PPCQueryTimebase() { return g_api->queryTimebase(); }
uint32_t PPCMmioRead32(uint32_t address) { return g_api->mmioRead32(address); }
void PPCMmioWrite32(uint32_t address, uint32_t value) { g_api->mmioWrite32(address, value); }

#ifdef LOLLIPOP_ENTRY_COUNTS
extern "C" uint32_t* volatile PPCEntryCounts = nullptr;
uint32_t* volatile* lc::moduleEntryCounts() { return &PPCEntryCounts; }
#else
uint32_t* volatile* lc::moduleEntryCounts() { return nullptr; }
#endif

#ifdef _WIN32
#define LC_MODULE_EXPORT __declspec(dllexport)
#else
#define LC_MODULE_EXPORT __attribute__((visibility("default")))  // the module builds with hidden visibility
#endif

extern "C" LC_MODULE_EXPORT const lc::GameModule* tenchu_module_init(const lc::RuntimeApi* api) {
    if (!api || api->abiVersion != lc::kModuleAbiVersion || api->contextSize != sizeof(PPCContext)) return nullptr;
    g_api = api;
    return lc::builtinModule();
}
