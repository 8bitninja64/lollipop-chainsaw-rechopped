// Runtime library imports: critical sections, strings, time, exceptions, printf.
#include "kernel.h"
#include "guest/host.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <cwctype>

using namespace lc;

// ---- Critical sections ------------------------------------------------------
// RTL_CRITICAL_SECTION: dispatcher header (16), lock count +0x10,
// recursion count +0x14, owning KTHREAD +0x18. Ownership is arbitrated on the
// host; the guest fields mirror it for code that inspects them.

namespace {
struct Stripe {
    std::mutex mutex;
    std::condition_variable condition;
};
std::array<Stripe, 64> stripes;
Stripe& stripeFor(uint32_t section) { return stripes[(section >> 4) % stripes.size()]; }

uint32_t owner() { return load32(currentContext().r13.u32 + 0x100); }

bool tryEnter(uint32_t section, uint32_t self) {
    const uint32_t current = load32(section + 0x18);
    if (current == self) {
        store32(section + 0x14, load32(section + 0x14) + 1);
        store32(section + 0x10, load32(section + 0x10) + 1);
        return true;
    }
    if (current) return false;
    store32(section + 0x18, self);
    store32(section + 0x14, 1);
    store32(section + 0x10, load32(section + 0x10) + 1);
    return true;
}
}  // namespace

LC_IMPORT(RtlInitializeCriticalSection) {
    const uint32_t section = ctx.r3.u32;
    std::memset(memory->host(section), 0, 28);
    *memory->host(section) = kSynchronizationEvent;
    *memory->host(section + 2) = 4;
    store32(section + 8, section + 8);
    store32(section + 12, section + 8);
    store32(section + 0x10, 0xFFFFFFFF);
}

LC_IMPORT(RtlEnterCriticalSection) {
    const uint32_t section = ctx.r3.u32, self = owner();
    auto& stripe = stripeFor(section);
    std::unique_lock lock(stripe.mutex);
    stripe.condition.wait(lock, [&] { return tryEnter(section, self); });
}

LC_IMPORT(RtlTryEnterCriticalSection) {
    const uint32_t section = ctx.r3.u32, self = owner();
    auto& stripe = stripeFor(section);
    std::lock_guard lock(stripe.mutex);
    ctx.r3.u64 = tryEnter(section, self);
}

LC_IMPORT(RtlLeaveCriticalSection) {
    const uint32_t section = ctx.r3.u32;
    auto& stripe = stripeFor(section);
    bool released = false;
    {
        std::lock_guard lock(stripe.mutex);
        if (load32(section + 0x18) != owner()) fatal("RtlLeaveCriticalSection by a non-owner");
        store32(section + 0x10, load32(section + 0x10) - 1);
        const uint32_t recursion = load32(section + 0x14) - 1;
        store32(section + 0x14, recursion);
        if (!recursion) {
            store32(section + 0x18, 0);
            released = true;
        }
    }
    if (released) stripe.condition.notify_all();
}

// ---- Strings and memory ---------------------------------------------------------

LC_IMPORT(RtlInitAnsiString) {
    const uint32_t target = ctx.r3.u32, source = ctx.r4.u32;
    const uint16_t length = uint16_t(source ? loadString(source, 0xFFFE).size() : 0);
    store16(target, length);
    store16(target + 2, source ? length + 1 : 0);
    store32(target + 4, source);
}

LC_IMPORT(RtlMultiByteToUnicodeN) {
    // (unicode, maxBytes, bytesWritten*, multiByte, multiByteBytes)
    const uint32_t count = (std::min)(ctx.r4.u32 / 2, ctx.r7.u32);
    for (uint32_t i = 0; i < count; ++i) store16(ctx.r3.u32 + i * 2, *memory->host(ctx.r6.u32 + i));
    if (ctx.r5.u32) store32(ctx.r5.u32, count * 2);
    ctx.r3.u64 = kStatusSuccess;
}

LC_IMPORT(RtlUnicodeToMultiByteN) {
    // (multiByte, maxBytes, bytesWritten*, unicode, unicodeBytes)
    const uint32_t count = (std::min)(ctx.r4.u32, ctx.r7.u32 / 2);
    for (uint32_t i = 0; i < count; ++i) {
        const uint16_t c = load16(ctx.r6.u32 + i * 2);
        *memory->host(ctx.r3.u32 + i) = uint8_t(c < 0x100 ? c : '?');
    }
    if (ctx.r5.u32) store32(ctx.r5.u32, count);
    ctx.r3.u64 = kStatusSuccess;
}

LC_IMPORT(RtlCompareMemoryUlong) {
    // (source, length, pattern) -> number of matching bytes
    uint32_t matched = 0;
    for (uint32_t offset = 0; offset + 4 <= ctx.r4.u32; offset += 4, matched += 4)
        if (load32(ctx.r3.u32 + offset) != ctx.r5.u32) break;
    ctx.r3.u64 = matched;
}

LC_IMPORT(RtlFillMemoryUlong) {
    for (uint32_t offset = 0; offset + 4 <= ctx.r4.u32; offset += 4) store32(ctx.r3.u32 + offset, ctx.r5.u32);
}

LC_IMPORT(RtlNtStatusToDosError) {
    switch (ctx.r3.u32) {
    case kStatusSuccess: ctx.r3.u64 = kErrorSuccess; break;
    case kStatusNoSuchFile:
    case kStatusObjectNameNotFound: ctx.r3.u64 = kErrorFileNotFound; break;
    case kStatusObjectPathNotFound: ctx.r3.u64 = kErrorPathNotFound; break;
    case kStatusAccessDenied: ctx.r3.u64 = kErrorAccessDenied; break;
    case kStatusObjectNameCollision: ctx.r3.u64 = kErrorAlreadyExists; break;
    case kStatusEndOfFile: ctx.r3.u64 = 38; break;  // ERROR_HANDLE_EOF
    case kStatusNoMoreFiles: ctx.r3.u64 = kErrorNoMoreFiles; break;
    case kStatusPending: ctx.r3.u64 = kErrorIoPending; break;
    case kStatusInvalidParameter: ctx.r3.u64 = kErrorInvalidParameter; break;
    case kStatusNoMemory: ctx.r3.u64 = 8; break;  // ERROR_NOT_ENOUGH_MEMORY
    default:
        ctx.r3.u64 = ctx.r3.u32 & 0xFFFF;
        break;
    }
}

// ---- Time --------------------------------------------------------------------------
// TIME_FIELDS: year, month, day, hour, minute, second, milliseconds, weekday (u16).

LC_IMPORT(RtlTimeToTimeFields) {
    const uint64_t time = load64(ctx.r3.u32);
    FILETIME file{uint32_t(time), uint32_t(time >> 32)};
    SYSTEMTIME system{};
    FileTimeToSystemTime(&file, &system);
    const uint32_t fields = ctx.r4.u32;
    store16(fields + 0, system.wYear);
    store16(fields + 2, system.wMonth);
    store16(fields + 4, system.wDay);
    store16(fields + 6, system.wHour);
    store16(fields + 8, system.wMinute);
    store16(fields + 10, system.wSecond);
    store16(fields + 12, system.wMilliseconds);
    store16(fields + 14, system.wDayOfWeek);
}

LC_IMPORT(RtlTimeFieldsToTime) {
    const uint32_t fields = ctx.r3.u32;
    SYSTEMTIME system{};
    system.wYear = load16(fields + 0);
    system.wMonth = load16(fields + 2);
    system.wDay = load16(fields + 4);
    system.wHour = load16(fields + 6);
    system.wMinute = load16(fields + 8);
    system.wSecond = load16(fields + 10);
    system.wMilliseconds = load16(fields + 12);
    FILETIME file{};
    if (!SystemTimeToFileTime(&system, &file)) { ctx.r3.u64 = 0; return; }
    store64(ctx.r4.u32, uint64_t(file.dwHighDateTime) << 32 | file.dwLowDateTime);
    ctx.r3.u64 = 1;
}

// ---- Executable --------------------------------------------------------------------

LC_IMPORT(RtlImageXexHeaderField) {
    // (xexHeader, key) -> inline value or pointer to the field data
    const uint32_t header = ctx.r3.u32, key = ctx.r4.u32;
    const uint32_t count = load32(header + 20);
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t entry = header + 24 + i * 8;
        if (load32(entry) != key) continue;
        ctx.r3.u64 = (key & 0xFF) <= 1 ? load32(entry + 4) : header + load32(entry + 4);
        return;
    }
    ctx.r3.u64 = 0;
}

LC_IMPORT(XexCheckExecutablePrivilege) { ctx.r3.u64 = 0; }

LC_IMPORT(XexGetModuleHandle) {
    // (name, handle*). Only the system modules are known.
    const std::string name = loadString(ctx.r3.u32);
    LC_TRACE("xex", "[xex] XexGetModuleHandle(%s)", name.c_str());
    if (_stricmp(name.c_str(), "xam.xex") && _stricmp(name.c_str(), "xboxkrnl.exe")) {
        store32(ctx.r4.u32, 0);
        ctx.r3.u64 = kStatusNoSuchFile;
        return;
    }
    store32(ctx.r4.u32, _stricmp(name.c_str(), "xam.xex") ? 0x80000001 : 0x80000002);
    ctx.r3.u64 = kStatusSuccess;
}

LC_IMPORT(XexGetProcedureAddress) {
    // (module, ordinal, address*). Dynamic lookups are not supported.
    logf("[xex] XexGetProcedureAddress(module %08X, ordinal %u) unavailable", ctx.r3.u32, ctx.r4.u32);
    store32(ctx.r5.u32, 0);
    ctx.r3.u64 = 0xC0000139;  // STATUS_ENTRYPOINT_NOT_FOUND
}

// ---- Exceptions --------------------------------------------------------------------

LC_IMPORT(RtlRaiseException) {
    // EXCEPTION_RECORD: code +0, flags +4, record +8, address +0xC,
    // parameter count +0x10, parameters +0x14.
    const uint32_t record = ctx.r3.u32;
    const uint32_t code = load32(record);
    if (code == 0x406D1388 && load32(record + 0x14) == 0x1000) {
        // The XDK SetThreadName convention.
        const std::string name = loadString(load32(record + 0x18), 64);
        const uint32_t threadId = load32(record + 0x1C);
        if (threadId == 0xFFFFFFFF && currentThread()) currentThread()->name = name;
        LC_TRACE("thread", "[thread] name %08X = %s", threadId, name.c_str());
        return;
    }
    fatal("RtlRaiseException code 0x%08X from 0x%08X", code, uint32_t(ctx.lr));
}

LC_IMPORT(RtlCaptureContext) { std::memset(memory->host(ctx.r3.u32), 0, 0x100); }
LC_IMPORT(RtlUnwind) { fatal("RtlUnwind: guest structured exception unwinding is not supported"); }
LC_IMPORT(__C_specific_handler) { fatal("__C_specific_handler reached"); }

// ---- printf --------------------------------------------------------------------------

namespace {
void writeBounded(uint32_t buffer, uint32_t capacity, const std::string& text, bool terminateOnTruncate) {
    const size_t count = (std::min<size_t>)(text.size(), capacity);
    std::memcpy(memory->host(buffer), text.data(), count);
    if (count < capacity) *memory->host(buffer + uint32_t(count)) = 0;
    else if (terminateOnTruncate && capacity) *memory->host(buffer + capacity - 1) = 0;
}
}  // namespace

LC_IMPORT(sprintf) {
    auto args = GuestArgs::fromRegisters(ctx, 5);
    const std::string text = formatGuest(loadString(ctx.r4.u32), args);
    std::memcpy(memory->host(ctx.r3.u32), text.c_str(), text.size() + 1);
    ctx.r3.u64 = uint32_t(text.size());
}

LC_IMPORT(_snprintf) {
    // (buffer, count, format, ...). Returns -1 on truncation (MSVC semantics).
    auto args = GuestArgs::fromRegisters(ctx, 6);
    const std::string text = formatGuest(loadString(ctx.r5.u32), args);
    writeBounded(ctx.r3.u32, ctx.r4.u32, text, false);
    ctx.r3.u64 = text.size() > ctx.r4.u32 ? uint64_t(-1) : text.size();
}

LC_IMPORT(_vsnprintf) {
    // (buffer, count, format, va_list)
    auto args = GuestArgs::fromVaList(ctx.r6.u32);
    const std::string text = formatGuest(loadString(ctx.r5.u32), args);
    writeBounded(ctx.r3.u32, ctx.r4.u32, text, false);
    ctx.r3.u64 = text.size() > ctx.r4.u32 ? uint64_t(-1) : text.size();
}

LC_IMPORT(DbgPrint) {
    auto args = GuestArgs::fromRegisters(ctx, 4);
    std::string text = formatGuest(loadString(ctx.r3.u32), args);
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
    if (traceEnabled("dbg")) logf("[guest] %s", text.c_str());
    ctx.r3.u64 = kStatusSuccess;
}

// ---- Imports added for Lollipop Chainsaw ----------------------------------------

LC_IMPORT(RtlInitializeCriticalSectionAndSpinCount) {
    // (section, spinCount): the spin count is not needed.
    const uint32_t section = ctx.r3.u32;
    std::memset(memory->host(section), 0, 28);
    *memory->host(section) = kSynchronizationEvent;
    *memory->host(section + 2) = 4;
    store32(section + 8, section + 8);
    store32(section + 12, section + 8);
    store32(section + 0x10, 0xFFFFFFFF);
    ctx.r3.u64 = kStatusSuccess;
}

// UNICODE_STRING { u16 length (bytes); u16 maximum; u32 buffer; }
LC_IMPORT(RtlInitUnicodeString) {
    const uint32_t target = ctx.r3.u32, source = ctx.r4.u32;
    const uint16_t length = uint16_t(source ? loadWideString(source, 0x7FFE).size() * 2 : 0);
    store16(target, length);
    store16(target + 2, source ? length + 2 : 0);
    store32(target + 4, source);
}

LC_IMPORT(RtlFreeAnsiString) {
    const uint32_t string = ctx.r3.u32;
    if (const uint32_t buffer = load32(string + 4)) memory->free(buffer);
    store16(string, 0);
    store16(string + 2, 0);
    store32(string + 4, 0);
}

LC_IMPORT(RtlUnicodeStringToAnsiString) {
    // (ansi*, unicode*, allocate)
    const uint32_t ansi = ctx.r3.u32, unicode = ctx.r4.u32;
    const uint32_t count = load16(unicode) / 2, source = load32(unicode + 4);
    uint32_t buffer = load32(ansi + 4);
    if (ctx.r5.u32 & 0xFF) {
        buffer = memory->allocateVirtual(count + 1, 0x1000);
        if (!buffer) { ctx.r3.u64 = kStatusNoMemory; return; }
        store16(ansi + 2, uint16_t(count + 1));
        store32(ansi + 4, buffer);
    } else if (load16(ansi + 2) < count + 1) {
        ctx.r3.u64 = kStatusBufferTooSmall;
        return;
    }
    for (uint32_t i = 0; i < count; ++i) {
        const uint16_t c = load16(source + i * 2);
        *memory->host(buffer + i) = uint8_t(c < 0x100 ? c : '?');
    }
    *memory->host(buffer + count) = 0;
    store16(ansi, uint16_t(count));
    ctx.r3.u64 = kStatusSuccess;
}

LC_IMPORT(RtlUpcaseUnicodeChar) {
    const uint16_t c = uint16_t(ctx.r3.u32);
#ifdef _WIN32
    ctx.r3.u64 = uint16_t(CharUpperW(reinterpret_cast<LPWSTR>(uintptr_t(c))));
#else
    ctx.r3.u64 = uint16_t(std::towupper(wint_t(c)));
#endif
}

LC_IMPORT(RtlCompareStringN) {
    // (string1, length1, string2, length2, caseInsensitive) -> <0, 0, >0
    const uint32_t a = ctx.r3.u32, b = ctx.r5.u32;
    const uint32_t lengthA = ctx.r4.u32, lengthB = ctx.r6.u32;
    const bool fold = ctx.r7.u32 & 0xFF;
    const uint32_t count = (std::min)(lengthA, lengthB);
    for (uint32_t i = 0; i < count; ++i) {
        int ca = *memory->host(a + i), cb = *memory->host(b + i);
        if (fold) { ca = toupper(ca); cb = toupper(cb); }
        if (ca != cb) { ctx.r3.u64 = uint64_t(int64_t(ca - cb)); return; }
    }
    ctx.r3.u64 = uint64_t(int64_t(int32_t(lengthA) - int32_t(lengthB)));
}

namespace {
// SHA-1 for XeCryptSha.
struct Sha1 {
    uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    uint8_t block[64];
    size_t used = 0;
    uint64_t total = 0;
    static uint32_t rol(uint32_t x, int n) { return (x << n) | (x >> (32 - n)); }
    void compress() {
        uint32_t w[80];
        for (int i = 0; i < 16; ++i)
            w[i] = uint32_t(block[i * 4]) << 24 | uint32_t(block[i * 4 + 1]) << 16 | uint32_t(block[i * 4 + 2]) << 8 |
                   block[i * 4 + 3];
        for (int i = 16; i < 80; ++i) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; ++i) {
            uint32_t f, k;
            if (i < 20) { f = (b & c) | (~b & d); k = 0x5A827999; }
            else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
            else { f = b ^ c ^ d; k = 0xCA62C1D6; }
            const uint32_t t = rol(a, 5) + f + e + k + w[i];
            e = d; d = c; c = rol(b, 30); b = a; a = t;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
    }
    void update(const uint8_t* data, size_t size) {
        total += size;
        while (size--) {
            block[used++] = *data++;
            if (used == 64) { compress(); used = 0; }
        }
    }
    void finish(uint8_t out[20]) {
        const uint64_t bits = total * 8;
        const uint8_t pad = 0x80, zero = 0;
        update(&pad, 1);
        while (used != 56) update(&zero, 1);
        for (int i = 7; i >= 0; --i) { const uint8_t byte = uint8_t(bits >> (i * 8)); update(&byte, 1); }
        for (int i = 0; i < 5; ++i)
            for (int j = 0; j < 4; ++j) out[i * 4 + j] = uint8_t(h[i] >> (24 - j * 8));
    }
};
}  // namespace

LC_IMPORT(XeCryptSha) {
    // (input1, size1, input2, size2, input3, size3, digest, digestSize)
    Sha1 sha;
    const uint32_t inputs[3][2] = {{ctx.r3.u32, ctx.r4.u32}, {ctx.r5.u32, ctx.r6.u32}, {ctx.r7.u32, ctx.r8.u32}};
    for (const auto& input : inputs)
        if (input[0] && input[1]) sha.update(memory->host(input[0]), input[1]);
    uint8_t digest[20];
    sha.finish(digest);
    if (ctx.r9.u32) std::memcpy(memory->host(ctx.r9.u32), digest, (std::min)(ctx.r10.u32, 20u));
}

// Console signatures (save files): signing writes an empty XE_CONSOLE_SIGNATURE, and every
// signature verifies.
LC_IMPORT(XeKeysConsolePrivateKeySign) {
    // (hash[20], signature*)
    if (ctx.r4.u32) std::memset(memory->host(ctx.r4.u32), 0, 0x228);
    ctx.r3.u64 = 1;
}
LC_IMPORT(XeKeysConsoleSignatureVerification) { ctx.r3.u64 = 1; }

namespace {
constexpr uint32_t kStatusNotFoundSection = 0xC0000225;  // STATUS_NOT_FOUND
// The PE headers in guest memory are little-endian.
uint32_t load32le(uint32_t address) { uint32_t v; std::memcpy(&v, memory->host(address), 4); return v; }
uint16_t load16le(uint32_t address) { uint16_t v; std::memcpy(&v, memory->host(address), 2); return v; }
}  // namespace

LC_IMPORT(XexGetModuleSection) {
    // (module, name, data*, size*): a section of the title's PE image.
    const std::string name = loadString(ctx.r4.u32, 8);
    const uint32_t image = 0x82000000, pe = image + load32le(image + 0x3C);
    const uint16_t count = load16le(pe + 6), optional = load16le(pe + 20);
    for (uint32_t i = 0, header = pe + 24 + optional; i < count; ++i, header += 40) {
        char section[9]{};
        std::memcpy(section, memory->host(header), 8);
        if (name != section) continue;
        if (ctx.r5.u32) store32(ctx.r5.u32, image + load32le(header + 12));
        if (ctx.r6.u32) store32(ctx.r6.u32, load32le(header + 8));
        ctx.r3.u64 = kStatusSuccess;
        return;
    }
    LC_TRACE("xex", "[xex] XexGetModuleSection(%s) not found", name.c_str());
    ctx.r3.u64 = kStatusNotFoundSection;
}

LC_IMPORT(XexLoadImage) {
    LC_TRACE("xex", "[xex] XexLoadImage(%s) unsupported", loadString(ctx.r3.u32).c_str());
    ctx.r3.u64 = kStatusNoSuchFile;
}
LC_IMPORT(XexLoadImageHeaders) { ctx.r3.u64 = kStatusNoSuchFile; }
LC_IMPORT(XexUnloadImage) { ctx.r3.u64 = kStatusSuccess; }
