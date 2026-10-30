// Networking imports. The port is offline: startup succeeds, the Ethernet
// link reports down and every socket operation fails with WSAENETDOWN.
#include "kernel.h"
#include "guest/host.h"

using namespace lc;

namespace {
constexpr uint32_t kSocketError = 0xFFFFFFFF;
constexpr uint32_t kNetworkDown = 10050;  // WSAENETDOWN
thread_local uint32_t lastError = 0;

void failSocket(PPCContext& ctx) {
    lastError = kNetworkDown;
    ctx.r3.u64 = kSocketError;
}
}  // namespace

// The first argument of every NetDll export is the calling stack (title = 1).
LC_IMPORT(NetDll_WSAStartup) {
    // (caller, version, WSADATA*)
    if (ctx.r5.u32) std::memset(memory->host(ctx.r5.u32), 0, 0x190);
    if (ctx.r5.u32) store16(ctx.r5.u32, 0x0202);
    ctx.r3.u64 = 0;
}
LC_IMPORT(NetDll_WSACleanup) { ctx.r3.u64 = 0; }
LC_IMPORT(NetDll_WSAGetLastError) { ctx.r3.u64 = lastError; }
LC_IMPORT(NetDll_XNetStartup) { ctx.r3.u64 = 0; }
LC_IMPORT(NetDll_XNetCleanup) { ctx.r3.u64 = 0; }
LC_IMPORT(NetDll_XNetGetEthernetLinkStatus) { ctx.r3.u64 = 0; }  // no link

LC_IMPORT(NetDll_XNetGetTitleXnAddr) {
    // (caller, XNADDR*) -> XNET_GET_XNADDR_NONE
    if (ctx.r4.u32) std::memset(memory->host(ctx.r4.u32), 0, 36);
    ctx.r3.u64 = 1;
}

LC_IMPORT(NetDll_XNetRandom) {
    // (caller, buffer, length)
    for (uint32_t i = 0; i < ctx.r5.u32; ++i) *memory->host(ctx.r4.u32 + i) = uint8_t(rand());
    ctx.r3.u64 = 0;
}

LC_IMPORT(NetDll_XNetCreateKey) { ctx.r3.u64 = kNetworkDown; }
LC_IMPORT(NetDll_XNetRegisterKey) { ctx.r3.u64 = kNetworkDown; }
LC_IMPORT(NetDll_XNetUnregisterKey) { ctx.r3.u64 = 0; }
LC_IMPORT(NetDll_XNetXnAddrToInAddr) { ctx.r3.u64 = kNetworkDown; }
LC_IMPORT(NetDll_XNetInAddrToXnAddr) { ctx.r3.u64 = kNetworkDown; }
LC_IMPORT(NetDll_XNetQosListen) { ctx.r3.u64 = kNetworkDown; }
LC_IMPORT(NetDll_XNetQosLookup) { ctx.r3.u64 = kNetworkDown; }
LC_IMPORT(NetDll_XNetQosRelease) { ctx.r3.u64 = 0; }

LC_IMPORT(NetDll_WSACreateEvent) {
    auto event = std::make_shared<KernelObject>(KernelObject::Kind::Event);
    event->dispatcher = createDispatcherObject(kNotificationEvent, 16, 0);
    ctx.r3.u64 = createHandle(event);
}
LC_IMPORT(NetDll_WSACloseEvent) { ctx.r3.u64 = closeHandle(ctx.r3.u32); }
LC_IMPORT(NetDll_WSAResetEvent) {
    auto event = lookupHandle(ctx.r3.u32);
    if (event && event->dispatcher) resetEvent(event->dispatcher);
    ctx.r3.u64 = event != nullptr;
}
LC_IMPORT(NetDll_WSAEventSelect) { failSocket(ctx); }
LC_IMPORT(NetDll_WSAWaitForMultipleEvents) { ctx.r3.u64 = 0x102; }  // WSA_WAIT_TIMEOUT

LC_IMPORT(NetDll_socket) { failSocket(ctx); }
LC_IMPORT(NetDll_closesocket) { ctx.r3.u64 = 0; }
LC_IMPORT(NetDll_shutdown) { failSocket(ctx); }
LC_IMPORT(NetDll_setsockopt) { failSocket(ctx); }
LC_IMPORT(NetDll_getsockopt) { failSocket(ctx); }
LC_IMPORT(NetDll_ioctlsocket) { failSocket(ctx); }
LC_IMPORT(NetDll_bind) { failSocket(ctx); }
LC_IMPORT(NetDll_connect) { failSocket(ctx); }
LC_IMPORT(NetDll_listen) { failSocket(ctx); }
LC_IMPORT(NetDll_accept) { failSocket(ctx); }
LC_IMPORT(NetDll_select) { failSocket(ctx); }
LC_IMPORT(NetDll_recv) { failSocket(ctx); }
LC_IMPORT(NetDll_recvfrom) { failSocket(ctx); }
LC_IMPORT(NetDll_send) { failSocket(ctx); }
LC_IMPORT(NetDll_sendto) { failSocket(ctx); }
LC_IMPORT(NetDll_getsockname) { failSocket(ctx); }

// ---- Imports added for Lollipop Chainsaw ----------------------------------------

LC_IMPORT(NetDll_WSASetLastError) { lastError = ctx.r4.u32; }
LC_IMPORT(NetDll_XNetConnect) { ctx.r3.u64 = kNetworkDown; }
LC_IMPORT(NetDll_XNetDnsLookup) { ctx.r3.u64 = kNetworkDown; }
LC_IMPORT(NetDll_XNetDnsRelease) { ctx.r3.u64 = 0; }
LC_IMPORT(NetDll_XNetQosGetListenStats) { ctx.r3.u64 = kNetworkDown; }
LC_IMPORT(NetDll_XNetServerToInAddr) { ctx.r3.u64 = kNetworkDown; }
LC_IMPORT(NetDll_XNetSetSystemLinkPort) { ctx.r3.u64 = 0; }
LC_IMPORT(NetDll_XNetUnregisterInAddr) { ctx.r3.u64 = 0; }
LC_IMPORT(NetDll_inet_addr) {
    // (caller?, "a.b.c.d") -> address in network order, INADDR_NONE when malformed
    const std::string text = loadString(ctx.r3.u32 < 0x10000 ? ctx.r4.u32 : ctx.r3.u32, 64);
    unsigned a, b, c, d;
    char tail;
    if (sscanf(text.c_str(), "%u.%u.%u.%u%c", &a, &b, &c, &d, &tail) == 4 && a < 256 && b < 256 && c < 256 && d < 256)
        ctx.r3.u64 = a << 24 | b << 16 | c << 8 | d;
    else
        ctx.r3.u64 = 0xFFFFFFFF;
}
