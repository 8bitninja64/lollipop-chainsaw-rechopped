// Host sampling profiler for one thread (LOLLIPOP_TRACE=hostprof): samples the
// instruction pointer every millisecond for LOLLIPOP_PROF's window and prints
// the hottest functions, resolved through the executable's PDB.
#include "kernel/kernel.h"
#include "kernel/control.h"

#ifdef _WIN32
#include <windows.h>
#include <dbghelp.h>
#endif

#include <algorithm>
#include <cstring>
#include <atomic>
#include <mutex>
#include <map>
#include <string>
#include <thread>
#include <vector>

namespace lc {

#ifdef _WIN32
namespace {
// LOLLIPOP_TRACE=spikeprof: every profiled thread is sampled all the time into a ring; for each
// slow present (reportSpike, from the spikes trace) each thread reports its hottest functions in
// exactly that interval.
struct SpikeRequest {
    int64_t from, to;
    double ms;
    uint64_t id;
};
std::mutex spikeMutex;
std::vector<SpikeRequest> spikeRequests;
uint64_t spikeSerial = 0;
int64_t steadyNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
std::mutex symbolMutex;  // DbgHelp is single-threaded
std::string symbolName(DWORD64 address) {
    HANDLE process = GetCurrentProcess();
    static const bool initialized = [process] {
        SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
        return SymInitialize(process, nullptr, TRUE) != FALSE;
    }();
    (void)initialized;
    alignas(SYMBOL_INFO) char buffer[sizeof(SYMBOL_INFO) + 256]{};
    auto* symbol = reinterpret_cast<SYMBOL_INFO*>(buffer);
    symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
    symbol->MaxNameLen = 255;
    DWORD64 displacement = 0;
    IMAGEHLP_MODULE64 module{sizeof(module)};
    std::string function = SymGetModuleInfo64(process, address, &module) ? std::string(module.ModuleName) : "?";
    if (SymFromAddr(process, address, &displacement, symbol)) function += std::string("!") + symbol->Name;
    return function;
}

// Unwinds a sampled thread on a copy of the top of its stack (rsp/rbp rebased into it) to the
// first frame inside our code. A frame-pointer or unwind record can still point outside the copy
// (a stale or partial stack): such a sample simply has no caller instead of crashing the game.
DWORD64 firstOwnFrameUnguarded(const CONTEXT& context, const uint8_t* stack, size_t copied, DWORD64 exeBase,
                               DWORD64 moduleBase) {
    const DWORD64 realRsp = context.Rsp, copyBase = reinterpret_cast<DWORD64>(stack);
    auto inCopy = [&](DWORD64 address) { return address >= realRsp && address + 8 <= realRsp + copied; };
    CONTEXT frame = context;
    frame.Rsp = copyBase;
    frame.Rbp = inCopy(context.Rbp) ? copyBase + (context.Rbp - realRsp) : 0;
    for (int depth = 0; depth < 32 && frame.Rip; ++depth) {
        DWORD64 imageBase = 0;
        auto* function = RtlLookupFunctionEntry(frame.Rip, &imageBase, nullptr);
        if ((imageBase == exeBase || imageBase == moduleBase) && depth > 0) return frame.Rip;
        if (frame.Rsp < copyBase || frame.Rsp + 64 > copyBase + copied) break;
        if (!function) {
            frame.Rip = *reinterpret_cast<DWORD64*>(frame.Rsp);
            frame.Rsp += 8;
        } else {
            void* handlerData = nullptr;
            DWORD64 establisher = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, frame.Rip, function, &frame, &handlerData, &establisher,
                             nullptr);
            frame.Rbp = inCopy(frame.Rbp) ? copyBase + (frame.Rbp - realRsp) : 0;
        }
    }
    return 0;
}
DWORD64 firstOwnFrame(const CONTEXT& context, const uint8_t* stack, size_t copied, DWORD64 exeBase, DWORD64 moduleBase) {
    __try {
        return firstOwnFrameUnguarded(context, stack, copied, exeBase, moduleBase);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

// The target is suspended only while its registers and the top of its stack are copied: anything
// that can take a lock (RtlLookupFunctionEntry, the heap, DbgHelp) waits until it runs again, or a
// thread suspended inside the loader (driver DLLs load on the CP thread at startup) deadlocks the
// sampler and with it the game. The unwind then runs on the copy.
void spikeSampler(HANDLE target, std::string label, DWORD64 stackBase) {
    struct Sample {
        int64_t time;
        DWORD64 rip, caller;
    };
    std::vector<Sample> ring(16384);
    size_t next = 0;
    uint64_t seen = 0;
    const DWORD64 exeBase = reinterpret_cast<DWORD64>(GetModuleHandleW(nullptr));
    const DWORD64 moduleBase = reinterpret_cast<DWORD64>(GetModuleHandleW(L"lollipop_game.dll"));
    std::map<DWORD64, std::string> names;
    constexpr size_t kStackCopy = 16384;
    alignas(16) static thread_local uint8_t stack[kStackCopy];
    for (;;) {
        CONTEXT context{};
        context.ContextFlags = CONTEXT_FULL;
        size_t copied = 0;
        bool sampled = false;
        if (SuspendThread(target) != DWORD(-1)) {
            if (GetThreadContext(target, &context) && context.Rsp < stackBase) {
                copied = size_t((std::min)(DWORD64(kStackCopy), stackBase - context.Rsp));
                memcpy(stack, reinterpret_cast<const void*>(context.Rsp), copied);
                sampled = true;
            }
            ResumeThread(target);
        }
        if (sampled) {
            // The first frame inside our code (the runtime or the game module), for samples in
            // system code (waits, driver calls), unwound on the copy.
            const DWORD64 caller = firstOwnFrame(context, stack, copied, exeBase, moduleBase);
            ring[next++ % ring.size()] = {steadyNs(), context.Rip, caller};
        }
        std::vector<SpikeRequest> work;
        {
            std::lock_guard lock(spikeMutex);
            for (const auto& request : spikeRequests)
                if (request.id > seen) work.push_back(request);
        }
        for (const auto& request : work) {
            seen = request.id;
            std::map<std::string, uint32_t> byFunction;
            uint32_t total = 0;
            for (const auto& sample : ring) {
                if (sample.time < request.from || sample.time > request.to) continue;
                ++total;
                std::string key;
                {
                    std::lock_guard lock(symbolMutex);
                    auto name = [&](DWORD64 address) -> const std::string& {
                        auto it = names.find(address);
                        if (it == names.end()) it = names.emplace(address, symbolName(address)).first;
                        return it->second;
                    };
                    key = name(sample.rip);
                    if (sample.caller) key += " <- " + name(sample.caller);
                }
                ++byFunction[key];
            }
            std::vector<std::pair<uint32_t, std::string>> sorted;
            for (const auto& [function, count] : byFunction) sorted.push_back({count, function});
            std::sort(sorted.rbegin(), sorted.rend());
            std::string line;
            char cell[32];
            for (size_t i = 0; i < sorted.size() && i < 6; ++i) {
                snprintf(cell, sizeof(cell), " | %.0f%% ", 100.0 * sorted[i].first / (std::max)(1u, total));
                line += cell + sorted[i].second;
            }
            logf("[spikeprof] #%llu %.1f ms %s: %u samples%s", (unsigned long long)request.id, request.ms,
                 label.c_str(), total, line.c_str());
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}
}  // namespace
#endif

void reportSpike(int64_t fromNs, int64_t toNs, double ms) {
#ifdef _WIN32
    if (!traceEnabled("spikeprof")) return;
    std::lock_guard lock(spikeMutex);
    spikeRequests.push_back({fromNs, toNs, ms, ++spikeSerial});
    if (spikeRequests.size() > 32) spikeRequests.erase(spikeRequests.begin());
#else
    (void)fromNs, (void)toNs, (void)ms;
#endif
}

void startHostProfiler(const char* name) {
    const bool spikes = traceEnabled("spikeprof");
    if (!traceEnabled("hostprof") && !spikes) return;
#ifndef _WIN32
    logf("[hostprof] the host profiler is Windows-only (use perf on Linux)");
    (void)name;
#else
    HANDLE target = nullptr;
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &target,
                    THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, 0);
    std::string label = name;
    if (spikes) {
        const DWORD64 stackBase = reinterpret_cast<DWORD64>(reinterpret_cast<NT_TIB*>(NtCurrentTeb())->StackBase);
        std::thread(spikeSampler, target, label, stackBase).detach();
        return;
    }
    std::thread([target, label] {
        int startSeconds = 8, durationSeconds = 10;
        char window[32]{};
        if (GetEnvironmentVariableA("LOLLIPOP_PROF", window, sizeof(window)))
            sscanf_s(window, "%d,%d", &startSeconds, &durationSeconds);
        // With a control file, the 'profile' command starts the window instead (for
        // every profiled thread: the first one to see the flag tells the others).
        static std::atomic<bool> started{false};
        if (control::active()) {
            while (!started) {
                if (control::takeFlag("profile")) started = true;
                else std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
        } else {
            std::this_thread::sleep_for(std::chrono::seconds(startSeconds));
        }
        std::map<DWORD64, uint32_t> samples, callers;
        // Our code: the runtime and the game module.
        const DWORD64 exeBase = reinterpret_cast<DWORD64>(GetModuleHandleW(nullptr));
        const DWORD64 moduleBase = reinterpret_cast<DWORD64>(GetModuleHandleW(L"lollipop_game.dll"));
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(durationSeconds);
        uint32_t total = 0;
        while (std::chrono::steady_clock::now() < end) {
            if (SuspendThread(target) != DWORD(-1)) {
                CONTEXT context{};
                context.ContextFlags = CONTEXT_FULL;
                if (GetThreadContext(target, &context)) {
                    ++samples[context.Rip];
                    ++total;
                    // Also attribute the sample to the first caller inside our code.
                    DWORD64 caller = 0;
                    CONTEXT frame = context;
                    for (int depth = 0; depth < 32; ++depth) {
                        DWORD64 imageBase = 0;
                        auto* function = RtlLookupFunctionEntry(frame.Rip, &imageBase, nullptr);
                        if ((imageBase == exeBase || imageBase == moduleBase) && depth > 0) {
                            caller = frame.Rip;
                            break;
                        }
                        if (!function) {
                            frame.Rip = *reinterpret_cast<DWORD64*>(frame.Rsp);
                            frame.Rsp += 8;
                        } else {
                            void* handlerData = nullptr;
                            DWORD64 establisher = 0;
                            RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, frame.Rip, function, &frame, &handlerData,
                                             &establisher, nullptr);
                        }
                        if (!frame.Rip) break;
                    }
                    if (caller) ++callers[caller];
                }
                ResumeThread(target);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        // DbgHelp is single-threaded: one report at a time.
        std::lock_guard lock(symbolMutex);
        HANDLE process = GetCurrentProcess();
        static const bool initialized = [process] {
            SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
            return SymInitialize(process, nullptr, TRUE) != FALSE;
        }();
        (void)initialized;
        auto report = [&](const std::map<DWORD64, uint32_t>& counts, const char* title) {
        std::map<std::string, uint32_t> byFunction;
        for (const auto& [address, count] : counts) {
            alignas(SYMBOL_INFO) char buffer[sizeof(SYMBOL_INFO) + 256]{};
            auto* symbol = reinterpret_cast<SYMBOL_INFO*>(buffer);
            symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
            symbol->MaxNameLen = 255;
            DWORD64 displacement = 0;
            IMAGEHLP_MODULE64 module{sizeof(module)};
            std::string function = SymGetModuleInfo64(process, address, &module) ? std::string(module.ModuleName) : "?";
            if (SymFromAddr(process, address, &displacement, symbol))
                function += std::string("!") + symbol->Name + (displacement > 0x10000 ? " (far)" : "");
            byFunction[function] += count;
        }
        std::vector<std::pair<uint32_t, std::string>> sorted;
        for (const auto& [function, count] : byFunction) sorted.push_back({count, function});
        std::sort(sorted.rbegin(), sorted.rend());
        logf("[hostprof] %s: %u samples, %s", label.c_str(), total, title);
        for (size_t i = 0; i < sorted.size() && i < 30; ++i)
            logf("[hostprof]   %5.1f%%  %s", 100.0 * sorted[i].first / (std::max)(1u, total), sorted[i].second.c_str());
        };
        report(samples, "by location");
        // LOLLIPOP_PROF_LINES=<function name part>: hottest source lines inside that function
        // (generated code lines carry the guest instruction as a comment).
        char focus[64]{};
        if (GetEnvironmentVariableA("LOLLIPOP_PROF_LINES", focus, sizeof(focus))) {
            std::map<std::pair<std::string, DWORD>, uint32_t> lines;
            for (const auto& [address, count] : samples) {
                alignas(SYMBOL_INFO) char buffer[sizeof(SYMBOL_INFO) + 256]{};
                auto* symbol = reinterpret_cast<SYMBOL_INFO*>(buffer);
                symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
                symbol->MaxNameLen = 255;
                DWORD64 displacement = 0;
                if (!SymFromAddr(process, address, &displacement, symbol) || !strstr(symbol->Name, focus)) continue;
                IMAGEHLP_LINE64 line{sizeof(line)};
                DWORD lineDisplacement = 0;
                if (SymGetLineFromAddr64(process, address, &lineDisplacement, &line))
                    lines[{line.FileName, line.LineNumber}] += count;
            }
            std::vector<std::pair<uint32_t, std::pair<std::string, DWORD>>> sorted;
            for (const auto& [where, count] : lines) sorted.push_back({count, where});
            std::sort(sorted.rbegin(), sorted.rend());
            for (size_t i = 0; i < sorted.size() && i < 40; ++i)
                logf("[hostprof] line %5.1f%%  %s:%lu", 100.0 * sorted[i].first / (std::max)(1u, total),
                     sorted[i].second.first.c_str(), sorted[i].second.second);
        }
        report(callers, "by first caller in the executable (outside calls only)");
    }).detach();
#endif
}

}  // namespace lc
