// Kernel executive imports: threads, synchronization, TLS, memory, time.
#include "kernel.h"
#ifdef _WIN32
#include <intrin.h>
#endif
#include "guest/host.h"
#include <atomic>
#include <cstring>
#include <immintrin.h>
#include <thread>

using namespace lc;

namespace {

const int64_t* readTimeout(uint32_t pointer, int64_t& storage) {
    if (!pointer) return nullptr;
    storage = int64_t(load64(pointer));
    return &storage;
}

std::atomic<uint32_t> tlsBitmap[2];

}  // namespace

// ---- Threads ----------------------------------------------------------------

// ExCreateThread(handle*, stackSize, threadId*, xapiStartup, start, context, flags)
LC_IMPORT(ExCreateThread) {
    const uint32_t handleOut = ctx.r3.u32, stackSize = ctx.r4.u32, idOut = ctx.r5.u32;
    const uint32_t startup = ctx.r6.u32, entry = ctx.r7.u32, argument = ctx.r8.u32, flags = ctx.r9.u32;
    uint32_t id = 0;
    LC_TRACE("thread", "[thread] ExCreateThread entry %08X flags %08X", entry, flags);
    // Bits 24-29 are an affinity mask; the thread starts on its lowest processor.
    int processor = -1;
    if (const uint32_t affinity = (flags >> 24) & 0x3F) {
        unsigned long lowest = 0;
        _BitScanForward(&lowest, affinity);
        processor = int(lowest);
    }
    const uint32_t handle = createThread(stackSize, entry, argument, startup, flags & 1, id, nullptr, processor);
    if (handleOut) store32(handleOut, handle);
    if (idOut) store32(idOut, id);
    ctx.r3.u64 = kStatusSuccess;
}

LC_IMPORT(ExTerminateThread) { throw ThreadExit{ctx.r3.u32}; }

LC_IMPORT(KeResumeThread) {
    auto thread = threadByKthread(ctx.r3.u32);
    LC_TRACE("thread", "[thread] KeResumeThread %08X -> %s", ctx.r3.u32, thread ? thread->name.c_str() : "unknown");
    ctx.r3.u64 = thread ? resumeThread(*thread) : 0;
}

LC_IMPORT(NtResumeThread) {
    auto object = lookupHandleAs<ThreadObject>(ctx.r3.u32);
    LC_TRACE("thread", "[thread] NtResumeThread %08X -> %s", ctx.r3.u32, object ? object->thread->name.c_str() : "unknown");
    if (!object) { ctx.r3.u64 = kStatusInvalidHandle; return; }
    const uint32_t previous = resumeThread(*object->thread);
    if (ctx.r4.u32) store32(ctx.r4.u32, previous);
    ctx.r3.u64 = kStatusSuccess;
}

LC_IMPORT(NtSuspendThread) {
    auto object = lookupHandleAs<ThreadObject>(ctx.r3.u32);
    if (!object) { ctx.r3.u64 = kStatusInvalidHandle; return; }
    const uint32_t previous = suspendThread(*object->thread);
    if (ctx.r4.u32) store32(ctx.r4.u32, previous);
    ctx.r3.u64 = kStatusSuccess;
}

LC_IMPORT(KeSetAffinityThread) {
    // (kthread, affinity, previous*). Host scheduling is left to Windows, but the
    // thread's processor number moves to the lowest allowed one: titles index
    // per-processor data with it (the audio workers' barrier needs distinct slots).
    auto thread = threadByKthread(ctx.r3.u32);
    LC_TRACE("thread", "[thread] KeSetAffinityThread %08X (%s) affinity %X", ctx.r3.u32,
             thread ? thread->name.c_str() : "unknown", ctx.r4.u32);
    uint32_t previous = 0x3F;
    if (thread && thread->pcr) {
        uint8_t* number = memory->host(thread->pcr + 0x10C);
        previous = 1u << *number;
        const uint32_t affinity = ctx.r4.u32 & 0x3F;
        if (affinity) {
            unsigned long processor = 0;
            _BitScanForward(&processor, affinity);
            *number = uint8_t(processor);
        }
    }
    if (ctx.r5.u32) store32(ctx.r5.u32, previous);
    ctx.r3.u64 = previous;
}

LC_IMPORT(KeSetBasePriorityThread) { ctx.r3.u64 = 0; }

LC_IMPORT(KeDelayExecutionThread) {
    // (mode, alertable, interval*)
    const int64_t interval = ctx.r5.u32 ? int64_t(load64(ctx.r5.u32)) : 0;
    // LOLLIPOP_TRACE=sleeps: every guest sleep with its requested and actual length and caller.
    static const bool traceSleeps = traceEnabled("sleeps");
    const auto start = traceSleeps ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const uint32_t lr = uint32_t(ctx.lr);
    ctx.r3.u64 = delayExecution(ctx.r4.u32 != 0, interval);
    if (traceSleeps)
        logf("[sleeps] %s asked %.3f ms%s, slept %.3f ms, lr %08X |%s", currentThread()->name.c_str(),
             (interval < 0 ? -interval : interval) / 1e4, interval >= 0 && interval != 0 ? " (absolute)" : "",
             std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count(), lr,
             guestBacktrace(ctx, 6).c_str());
}

LC_IMPORT(KeGetCurrentProcessType) { ctx.r3.u64 = 1; }  // title process
LC_IMPORT(KeEnableFpuExceptions) {}
LC_IMPORT(KeEnterCriticalRegion) {}
LC_IMPORT(KeLeaveCriticalRegion) {}
LC_IMPORT(KiApcNormalRoutineNop) {}
LC_IMPORT(KeLockL2) { ctx.r3.u64 = 0; }
LC_IMPORT(KeUnlockL2) {}

// ---- Dispatcher objects -----------------------------------------------------------

LC_IMPORT(KeSetEvent) {
    LC_TRACE("evt", "[evt] %-20s KeSetEvent %08X type %u state %d lr %08X", currentThread()->name.c_str(), ctx.r3.u32,
             *memory->host(ctx.r3.u32), int32_t(load32(ctx.r3.u32 + 4)), uint32_t(ctx.lr));
    ctx.r3.u64 = uint32_t(setEvent(ctx.r3.u32));
}
LC_IMPORT(KeResetEvent) {
    LC_TRACE("evt", "[evt] %-20s KeResetEvent %08X state %d lr %08X", currentThread()->name.c_str(), ctx.r3.u32,
             int32_t(load32(ctx.r3.u32 + 4)), uint32_t(ctx.lr));
    ctx.r3.u64 = uint32_t(resetEvent(ctx.r3.u32));
}

LC_IMPORT(KeInitializeSemaphore) {
    // (semaphore, count, limit): header type 5 plus limit at +0x10.
    const uint32_t semaphore = ctx.r3.u32;
    *memory->host(semaphore) = kSemaphore;
    *memory->host(semaphore + 2) = 5;
    store32(semaphore + 4, ctx.r4.u32);
    store32(semaphore + 8, semaphore + 8);
    store32(semaphore + 12, semaphore + 8);
    store32(semaphore + 16, ctx.r5.u32);
    wakeWaiters();
}

LC_IMPORT(KeReleaseSemaphore) {
    // (semaphore, increment, adjustment, wait) -> previous count
    int32_t previous = 0;
    if (releaseSemaphore(ctx.r3.u32, int32_t(ctx.r5.u32), previous) != kStatusSuccess)
        fatal("KeReleaseSemaphore exceeded the semaphore limit");
    ctx.r3.u64 = uint32_t(previous);
}

LC_IMPORT(KeWaitForSingleObject) {
    // (object, reason, mode, alertable, timeout*)
    int64_t storage;
    const int64_t* timeout = readTimeout(ctx.r7.u32, storage);
    LC_TRACE("evt", "[evt] %-20s KeWaitForSingleObject %08X type %u state %d lr %08X%s", currentThread()->name.c_str(),
             ctx.r3.u32, *memory->host(ctx.r3.u32), int32_t(load32(ctx.r3.u32 + 4)), uint32_t(ctx.lr),
             timeout ? " (timeout)" : "");
    const uint32_t object = ctx.r3.u32;
    ctx.r3.u64 = waitForObjects({object}, false, ctx.r6.u32 != 0, timeout);
    LC_TRACE("evt", "[evt] %-20s   woke %08X status %X", currentThread()->name.c_str(), object, ctx.r3.u32);
}

LC_IMPORT(KeWaitForMultipleObjects) {
    // (count, objects*, waitType, reason, mode, alertable, timeout*, waitBlocks)
    std::vector<uint32_t> objects(ctx.r3.u32);
    for (uint32_t i = 0; i < objects.size(); ++i) objects[i] = load32(ctx.r4.u32 + i * 4);
    int64_t storage;
    const int64_t* timeout = readTimeout(ctx.r9.u32, storage);
    LC_TRACE("evt", "[evt] %-20s KeWaitForMultipleObjects count %u first %08X all %u lr %08X",
             currentThread()->name.c_str(), uint32_t(objects.size()), objects.empty() ? 0 : objects[0],
             ctx.r5.u32 == 0, uint32_t(ctx.lr));
    ctx.r3.u64 = waitForObjects(objects, ctx.r5.u32 == 0, ctx.r8.u32 != 0, timeout);
    LC_TRACE("evt", "[evt] %-20s KeWaitForMultipleObjects -> %08X", currentThread()->name.c_str(), ctx.r3.u32);
}

namespace {
struct EventObject : KernelObject {
    EventObject() : KernelObject(Kind::Event) {}
};
struct TimerObject : KernelObject {
    TimerObject() : KernelObject(Kind::Timer) {}
    std::mutex mutex;
    uint64_t generation = 0;
};

uint32_t dispatcherForHandle(uint32_t handle) {
    auto object = lookupHandle(handle);
    return object ? object->dispatcher : 0;
}
}  // namespace

LC_IMPORT(NtCreateEvent) {
    // (handle*, attributes*, type, initialState). Type 0 = notification.
    auto object = std::make_shared<EventObject>();
    object->dispatcher = createDispatcherObject(ctx.r5.u32 ? kSynchronizationEvent : kNotificationEvent, 16,
                                                ctx.r6.u32 ? 1 : 0);
    store32(ctx.r3.u32, createHandle(object));
    ctx.r3.u64 = kStatusSuccess;
}

LC_IMPORT(NtSetEvent) {
    const uint32_t dispatcher = dispatcherForHandle(ctx.r3.u32);
    if (!dispatcher) { ctx.r3.u64 = kStatusInvalidHandle; return; }
    const int32_t previous = setEvent(dispatcher);
    if (ctx.r4.u32) store32(ctx.r4.u32, uint32_t(previous));
    ctx.r3.u64 = kStatusSuccess;
}

LC_IMPORT(NtClearEvent) {
    const uint32_t dispatcher = dispatcherForHandle(ctx.r3.u32);
    if (!dispatcher) { ctx.r3.u64 = kStatusInvalidHandle; return; }
    resetEvent(dispatcher);
    ctx.r3.u64 = kStatusSuccess;
}

LC_IMPORT(NtWaitForSingleObjectEx) {
    // (handle, mode, alertable, timeout*)
    const uint32_t dispatcher = dispatcherForHandle(ctx.r3.u32);
    if (!dispatcher) { ctx.r3.u64 = kStatusInvalidHandle; return; }
    int64_t storage;
    const int64_t* timeout = readTimeout(ctx.r6.u32, storage);
    ctx.r3.u64 = waitForObjects({dispatcher}, false, ctx.r5.u32 != 0, timeout);
}

LC_IMPORT(NtCreateTimer) {
    // (handle*, attributes*, type). Type 0 = notification timer.
    auto object = std::make_shared<TimerObject>();
    object->dispatcher = createDispatcherObject(ctx.r5.u32 ? kSynchronizationTimer : kNotificationTimer, 0x28, 0);
    store32(ctx.r3.u32, createHandle(object));
    ctx.r3.u64 = kStatusSuccess;
}

LC_IMPORT(NtSetTimerEx) {
    // (handle, dueTime*, apcRoutine, apcMode, apcContext, resume, period(ms), previousState*)
    auto timer = lookupHandleAs<TimerObject>(ctx.r3.u32);
    if (!timer) { ctx.r3.u64 = kStatusInvalidHandle; return; }
    const int64_t due = int64_t(load64(ctx.r4.u32));
    const uint32_t routine = ctx.r5.u32, context = ctx.r7.u32;
    const uint32_t period = ctx.r9.u32;
    if (ctx.r10.u32) store32(ctx.r10.u32, load32(timer->dispatcher + 4));
    resetEvent(timer->dispatcher);
    uint64_t generation;
    {
        std::lock_guard lock(timer->mutex);
        generation = ++timer->generation;
    }
    GuestThread* owner = currentThread();
    std::thread([timer, due, routine, context, period, generation, owner] {
        auto next = std::chrono::steady_clock::now() +
                    std::chrono::nanoseconds(due < 0 ? -due * 100 : 0);
        for (;;) {
            std::this_thread::sleep_until(next);
            {
                std::lock_guard lock(timer->mutex);
                if (timer->generation != generation) return;
            }
            signalObject(timer->dispatcher, 1);
            if (routine) {
                FILETIME now;
                GetSystemTimeAsFileTime(&now);
                queueApc(owner, Apc{routine, {context, now.dwLowDateTime, now.dwHighDateTime}});
            }
            if (!period) return;
            next += std::chrono::milliseconds(period);
        }
    }).detach();
    ctx.r3.u64 = kStatusSuccess;
}

LC_IMPORT(NtCancelTimer) {
    auto timer = lookupHandleAs<TimerObject>(ctx.r3.u32);
    if (!timer) { ctx.r3.u64 = kStatusInvalidHandle; return; }
    {
        std::lock_guard lock(timer->mutex);
        ++timer->generation;
    }
    if (ctx.r4.u32) store32(ctx.r4.u32, load32(timer->dispatcher + 4));
    ctx.r3.u64 = kStatusSuccess;
}

LC_IMPORT(NtClose) { ctx.r3.u64 = closeHandle(ctx.r3.u32) ? kStatusSuccess : kStatusInvalidHandle; }

LC_IMPORT(NtDuplicateObject) {
    // (source, target*, options)
    const uint32_t handle = duplicateHandle(ctx.r3.u32);
    if (!handle) { ctx.r3.u64 = kStatusInvalidHandle; return; }
    if (ctx.r4.u32) store32(ctx.r4.u32, handle);
    if (ctx.r5.u32 & 1) closeHandle(ctx.r3.u32);  // DUPLICATE_CLOSE_SOURCE
    ctx.r3.u64 = kStatusSuccess;
}

LC_IMPORT(ObReferenceObjectByHandle) {
    // (handle, objectType, object*) -> guest body of the object
    auto object = lookupHandle(ctx.r3.u32);
    if (!object) { ctx.r3.u64 = kStatusInvalidHandle; return; }
    uint32_t body = object->dispatcher;
    if (!body) fatal("ObReferenceObjectByHandle on a non-dispatcher object");
    if (ctx.r5.u32) store32(ctx.r5.u32, body);
    ctx.r3.u64 = kStatusSuccess;
}

LC_IMPORT(ObDereferenceObject) {}

// ---- Spin locks and IRQL ----------------------------------------------------------

namespace {
void spinAcquire(uint32_t lock) {
    std::atomic_ref<uint32_t> word(*memory->host<uint32_t>(lock));
    const uint32_t owner = _byteswap_ulong(currentContext().r13.u32);
    for (uint32_t expected = 0; !word.compare_exchange_weak(expected, owner); expected = 0) _mm_pause();
}
void spinRelease(uint32_t lock) { std::atomic_ref<uint32_t>(*memory->host<uint32_t>(lock)).store(0); }
}  // namespace

LC_IMPORT(KfAcquireSpinLock) { spinAcquire(ctx.r3.u32); ctx.r3.u64 = 0; }
LC_IMPORT(KfReleaseSpinLock) { spinRelease(ctx.r3.u32); }
LC_IMPORT(KeAcquireSpinLockAtRaisedIrql) { spinAcquire(ctx.r3.u32); }
LC_IMPORT(KeReleaseSpinLockFromRaisedIrql) { spinRelease(ctx.r3.u32); }
LC_IMPORT(KeRaiseIrqlToDpcLevel) { ctx.r3.u64 = 0; }
LC_IMPORT(KfLowerIrql) {}

// ---- Thread local storage -----------------------------------------------------------
// Dynamic slots follow the static TLS block of each thread.

LC_IMPORT(KeTlsAlloc) {
    for (uint32_t index = 0; index < 64; ++index) {
        auto& word = tlsBitmap[index / 32];
        const uint32_t bit = 1u << (index % 32);
        if (word.fetch_or(bit) & bit) continue;
        ctx.r3.u64 = index;
        return;
    }
    ctx.r3.u64 = 0xFFFFFFFF;
}

LC_IMPORT(KeTlsFree) {
    const uint32_t index = ctx.r3.u32;
    if (index < 64) tlsBitmap[index / 32].fetch_and(~(1u << (index % 32)));
    ctx.r3.u64 = index < 64;
}

LC_IMPORT(KeTlsGetValue) {
    const uint32_t index = ctx.r3.u32;
    ctx.r3.u64 = index < 64 ? load32(currentThread()->tls + staticTlsSize() + index * 4) : 0;
}

LC_IMPORT(KeTlsSetValue) {
    const uint32_t index = ctx.r3.u32;
    if (index < 64) store32(currentThread()->tls + staticTlsSize() + index * 4, ctx.r4.u32);
    ctx.r3.u64 = index < 64;
}

// ---- Memory -------------------------------------------------------------------------

LC_IMPORT(NtAllocateVirtualMemory) {
    // (base*, size*, allocationType, protect, zeroBits). MEM_RESERVE 0x2000,
    // MEM_COMMIT 0x1000; the high bits select page sizes and are ignored.
    const uint32_t basePtr = ctx.r3.u32, sizePtr = ctx.r4.u32, type = ctx.r5.u32;
    const uint32_t requested = load32(basePtr), size = load32(sizePtr);
    LC_TRACE("mem", "[mem] NtAllocateVirtualMemory base=%08X size=%X type=%X protect=%X", requested, size, type,
             ctx.r6.u32);
    if (!size || !(type & 0x3000)) { ctx.r3.u64 = kStatusInvalidParameter; return; }
    if (size >= 0x20000000)  // more than the console has: a title bug or a translation bug upstream
        logf("[mem] NtAllocateVirtualMemory of 0x%X bytes refused, from%s", size, guestBacktrace(ctx, 16).c_str());
    uint32_t address = requested;
    const auto existing = requested ? memory->queryVirtual(requested) : Memory::RegionInfo{};
    if (!requested || (type & 0x2000) || existing.state == 0x10000) {
        address = memory->reserveVirtual(size, requested, (type & 0x20000000) != 0);
        if (!address) { ctx.r3.u64 = kStatusNoMemory; return; }
    }
    uint32_t span = size;
    if (type & 0x1000) {
        // Commit whole pages covering [address, address + size). MEM_LARGE_PAGES
        // (0x20000000) means 64 KiB pages; callers rely on the rounded size.
        const uint32_t pageMask = type & 0x20000000 ? 0xFFFFu : 0xFFFu;
        const uint32_t first = address & ~pageMask;
        span = uint32_t(((uint64_t(address) + size + pageMask) & ~uint64_t(pageMask)) - first);
        address = first;
        if (!memory->commitVirtual(address, span)) { ctx.r3.u64 = kStatusNoMemory; return; }
    } else {
        span = (size + 0xFFFF) & ~0xFFFFu;
    }
    store32(basePtr, address);
    store32(sizePtr, span);
    LC_TRACE("mem", "[mem]   -> %08X size %X", address, span);
    if (traceEnabled("membt")) logf("[membt] %08X from%s", address, guestBacktrace(ctx, 10).c_str());
    ctx.r3.u64 = kStatusSuccess;
}

LC_IMPORT(NtFreeVirtualMemory) {
    // (base*, size*, freeType). MEM_DECOMMIT 0x4000, MEM_RELEASE 0x8000.
    const uint32_t address = load32(ctx.r3.u32);
    const uint32_t size = ctx.r4.u32 ? load32(ctx.r4.u32) : 0;
    LC_TRACE("mem", "[mem] NtFreeVirtualMemory base=%08X size=%X type=%X", address, size, ctx.r5.u32);
    if (ctx.r5.u32 & 0x8000) {
        ctx.r3.u64 = memory->free(address) ? kStatusSuccess : kStatusInvalidParameter;
        return;
    }
    if (ctx.r5.u32 & 0x4000) {
        auto region = memory->queryVirtual(address);
        const uint32_t span = size ? size : region.allocationBase + memory->allocationSize(region.allocationBase) - address;
        ctx.r3.u64 = memory->decommitVirtual(address, span) ? kStatusSuccess : kStatusInvalidParameter;
        return;
    }
    ctx.r3.u64 = kStatusInvalidParameter;
}

LC_IMPORT(NtQueryVirtualMemory) {
    // (address, MEMORY_BASIC_INFORMATION*)
    const uint32_t info = ctx.r4.u32;
    const auto region = memory->queryVirtual(ctx.r3.u32);
    const bool committed = region.state == 0x1000;
    store32(info + 0, region.base);
    store32(info + 4, region.allocationBase);
    store32(info + 8, region.allocationBase ? 4 : 0);   // allocation protect
    store32(info + 12, region.size);
    store32(info + 16, region.state);
    store32(info + 20, committed ? 4 : 0);               // PAGE_READWRITE
    store32(info + 24, region.allocationBase ? 0x20000 : 0);  // MEM_PRIVATE
    ctx.r3.u64 = kStatusSuccess;
}

LC_IMPORT(MmAllocatePhysicalMemoryEx) {
    // (flags, size, protect, minAddress, maxAddress, alignment)
    const uint32_t size = ctx.r4.u32, protect = ctx.r5.u32;
    const uint32_t alias = protect & 0x20000000 ? 0xA0000000 : protect & 0x80000000 ? 0xC0000000 : 0xE0000000;
    const uint32_t pageSize = alias == 0xA0000000 ? 0x10000 : alias == 0xC0000000 ? 0x1000000 : 0x1000;
    const uint32_t alignment = (std::max)(ctx.r8.u32, pageSize);
    const uint32_t maximum = ctx.r7.u32 ? ctx.r7.u32 : Memory::kPhysicalSize - 1;
    const uint32_t address = memory->allocatePhysical((size + pageSize - 1) & ~(pageSize - 1), alignment, alias,
                                                      ctx.r6.u32, maximum);
    LC_TRACE("mem", "[mem] MmAllocatePhysicalMemoryEx size=%X protect=%X -> %08X", size, protect, address);
    if (!address) logf("[mem] physical allocation of 0x%X bytes failed", size);
    ctx.r3.u64 = address;
}

LC_IMPORT(MmFreePhysicalMemory) { memory->free(ctx.r4.u32); }
LC_IMPORT(MmGetPhysicalAddress) {
    const uint32_t address = ctx.r3.u32;
    ctx.r3.u64 = address >= 0xA0000000 ? Memory::physicalAddress(address) : address;
}
LC_IMPORT(MmQueryAddressProtect) { ctx.r3.u64 = 4; }  // PAGE_READWRITE

LC_IMPORT(MmQueryStatistics) {
    // MM_STATISTICS: u32 length first; page counts follow.
    const uint32_t stats = ctx.r3.u32;
    const uint32_t length = load32(stats);
    if (length != 0x68) { ctx.r3.u64 = kStatusBufferTooSmall; return; }
    std::memset(memory->host(stats + 4), 0, length - 4);
    const uint32_t totalPages = Memory::kPhysicalSize / 0x1000;
    const uint32_t usedPages = uint32_t(memory->physicalBytesInUse() / 0x1000);
    store32(stats + 4, totalPages);
    store32(stats + 8, 0x200);                          // kernel pages
    store32(stats + 12, totalPages - usedPages - 0x200); // available pages
    store32(stats + 32, usedPages);                     // title physical pages
    ctx.r3.u64 = kStatusSuccess;
}

// ---- Time -----------------------------------------------------------------------------

LC_IMPORT(KeQueryPerformanceFrequency) { ctx.r3.u64 = 49875000; }

LC_IMPORT(KeQuerySystemTime) {
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    store64(ctx.r3.u32, uint64_t(now.dwHighDateTime) << 32 | now.dwLowDateTime);
}

// ---- Failure paths ----------------------------------------------------------------------

LC_IMPORT(KeBugCheck) { fatal("KeBugCheck 0x%08X", ctx.r3.u32); }
LC_IMPORT(KeBugCheckEx) {
    fatal("KeBugCheckEx 0x%08X (%08X %08X %08X %08X)", ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32);
}
LC_IMPORT(DbgBreakPoint) { logf("[kernel] DbgBreakPoint from 0x%08X ignored", uint32_t(ctx.lr)); }
LC_IMPORT(HalReturnToFirmware) {
    logf("[kernel] HalReturnToFirmware(%u): title requested shutdown", ctx.r3.u32);
    ExitProcess(0);
}
LC_IMPORT(ExRegisterTitleTerminateNotification) {}

// ---- Imports added for Lollipop Chainsaw ----------------------------------------

namespace {
struct SemaphoreObject : KernelObject {
    SemaphoreObject() : KernelObject(Kind::Semaphore) {}
};
struct MutantObject : KernelObject {
    MutantObject() : KernelObject(Kind::Mutant) {}
};
}  // namespace

LC_IMPORT(NtCreateSemaphore) {
    // (handle*, attributes*, count, limit)
    auto object = std::make_shared<SemaphoreObject>();
    object->dispatcher = createDispatcherObject(kSemaphore, 0x14, int32_t(ctx.r5.u32));
    store32(object->dispatcher + 16, ctx.r6.u32);
    store32(ctx.r3.u32, createHandle(object));
    ctx.r3.u64 = kStatusSuccess;
}

LC_IMPORT(NtReleaseSemaphore) {
    // (handle, adjustment, previous*)
    const uint32_t dispatcher = dispatcherForHandle(ctx.r3.u32);
    if (!dispatcher) { ctx.r3.u64 = kStatusInvalidHandle; return; }
    int32_t previous = 0;
    const uint32_t status = releaseSemaphore(dispatcher, int32_t(ctx.r4.u32), previous);
    if (ctx.r5.u32) store32(ctx.r5.u32, uint32_t(previous));
    ctx.r3.u64 = status;
}

LC_IMPORT(NtCreateMutant) {
    // (handle*, attributes*, initialOwner)
    auto object = std::make_shared<MutantObject>();
    object->dispatcher = createDispatcherObject(kMutant, 0x20, 1);
    const uint32_t handle = createHandle(object);
    store32(ctx.r3.u32, handle);
    if (ctx.r5.u32) waitForObjects({object->dispatcher}, false, false, nullptr);  // take ownership
    ctx.r3.u64 = kStatusSuccess;
}

LC_IMPORT(NtReleaseMutant) {
    // (handle, previous*)
    const uint32_t dispatcher = dispatcherForHandle(ctx.r3.u32);
    if (!dispatcher) { ctx.r3.u64 = kStatusInvalidHandle; return; }
    int32_t previous = 0;
    const uint32_t status = releaseMutant(dispatcher, previous);
    if (ctx.r4.u32) store32(ctx.r4.u32, uint32_t(previous));
    ctx.r3.u64 = status;
}

LC_IMPORT(NtPulseEvent) {
    // (handle, previous*)
    const uint32_t dispatcher = dispatcherForHandle(ctx.r3.u32);
    if (!dispatcher) { ctx.r3.u64 = kStatusInvalidHandle; return; }
    const int32_t previous = pulseEvent(dispatcher);
    if (ctx.r4.u32) store32(ctx.r4.u32, uint32_t(previous));
    ctx.r3.u64 = kStatusSuccess;
}

LC_IMPORT(NtWaitForMultipleObjectsEx) {
    // (count, handles*, waitType (0 all, 1 any), mode, alertable, timeout*)
    std::vector<uint32_t> objects(ctx.r3.u32);
    for (uint32_t i = 0; i < objects.size(); ++i) {
        objects[i] = dispatcherForHandle(load32(ctx.r4.u32 + i * 4));
        if (!objects[i]) { ctx.r3.u64 = kStatusInvalidHandle; return; }
    }
    int64_t storage;
    const int64_t* timeout = readTimeout(ctx.r8.u32, storage);
    ctx.r3.u64 = waitForObjects(objects, ctx.r5.u32 == 0, ctx.r7.u32 != 0, timeout);
}

LC_IMPORT(NtYieldExecution) {
    std::this_thread::yield();
    ctx.r3.u64 = kStatusSuccess;
}

LC_IMPORT(KeQueryBasePriorityThread) { ctx.r3.u64 = 0; }
LC_IMPORT(KeSetCurrentProcessType) {}

// KDPC: type +0, routine +0xC (kept at +0x10 here), context +0x10. Deferred procedure calls
// run at once on the calling thread: (dpc, context, argument1, argument2).
LC_IMPORT(KeInitializeDpc) {
    const uint32_t dpc = ctx.r3.u32;
    std::memset(memory->host(dpc), 0, 0x1C);
    store16(dpc, 19);
    store32(dpc + 0x0C, ctx.r4.u32);
    store32(dpc + 0x10, ctx.r5.u32);
}
LC_IMPORT(KeInsertQueueDpc) {
    const uint32_t dpc = ctx.r3.u32, routine = load32(dpc + 0x0C);
    if (routine) callGuest(routine, {dpc, load32(dpc + 0x10), ctx.r4.u32, ctx.r5.u32});
    ctx.r3.u64 = 1;
}

// Pool memory comes from the virtual heap.
LC_IMPORT(ExAllocatePool) { ctx.r3.u64 = memory->allocateVirtual((std::max)(ctx.r3.u32, 1u), 0x1000); }
LC_IMPORT(ExAllocatePoolTypeWithTag) {
    // (size, tag, type)
    ctx.r3.u64 = memory->allocateVirtual((std::max)(ctx.r3.u32, 1u), 0x1000);
}
LC_IMPORT(ExFreePool) { memory->free(ctx.r3.u32); }

LC_IMPORT(MmMapIoSpace) {}  // (physical, size, protect): the address stays as it is
LC_IMPORT(MmSetAddressProtect) {}

// SLIST_HEADER: {u32 next; u16 depth; u16 sequence}, changed with a 64-bit CAS like the
// guest's own lwarx/stwcx. pushes.
namespace {
uint64_t* slist(uint32_t head) { return reinterpret_cast<uint64_t*>(memory->host(head)); }
}
LC_IMPORT(InterlockedPopEntrySList) {
    const uint32_t head = ctx.r3.u32;
    for (;;) {
        const uint64_t old = __atomic_load_n(slist(head), __ATOMIC_SEQ_CST);
        const uint64_t value = __builtin_bswap64(old);
        const uint32_t first = uint32_t(value >> 32);
        if (!first) { ctx.r3.u64 = 0; return; }
        const uint32_t depth = (uint32_t(value) >> 16) & 0xFFFF, sequence = uint32_t(value) & 0xFFFF;
        const uint64_t next = uint64_t(load32(first)) << 32 | ((depth - 1) & 0xFFFF) << 16 | ((sequence + 1) & 0xFFFF);
        uint64_t expected = old;
        if (__atomic_compare_exchange_n(slist(head), &expected, __builtin_bswap64(next), false, __ATOMIC_SEQ_CST,
                                        __ATOMIC_SEQ_CST)) {
            ctx.r3.u64 = first;
            return;
        }
    }
}
LC_IMPORT(InterlockedFlushSList) {
    const uint32_t head = ctx.r3.u32;
    for (;;) {
        const uint64_t old = __atomic_load_n(slist(head), __ATOMIC_SEQ_CST);
        const uint64_t value = __builtin_bswap64(old);
        const uint64_t next = uint64_t((uint32_t(value) + 1) & 0xFFFF);
        uint64_t expected = old;
        if (__atomic_compare_exchange_n(slist(head), &expected, __builtin_bswap64(next), false, __ATOMIC_SEQ_CST,
                                        __ATOMIC_SEQ_CST)) {
            ctx.r3.u64 = uint32_t(value >> 32);
            return;
        }
    }
}

LC_IMPORT(ObIsTitleObject) { ctx.r3.u64 = 1; }
LC_IMPORT(ObReferenceObject) {}

// Drivers and devices: the title's own file system devices (STFS packages, cache partitions)
// are not supported; it falls back to the plain paths.
LC_IMPORT(IoCreateDevice) {
    LC_TRACE("io", "[io] IoCreateDevice (unsupported) lr %08X", uint32_t(ctx.lr));
    ctx.r3.u64 = kStatusNotSupported;
}
LC_IMPORT(IoDeleteDevice) {}
LC_IMPORT(IoCompleteRequest) {}
LC_IMPORT(IoInvalidDeviceRequest) { ctx.r3.u64 = kStatusNotSupported; }
LC_IMPORT(IoCheckShareAccess) { ctx.r3.u64 = kStatusSuccess; }
LC_IMPORT(IoSetShareAccess) {}
LC_IMPORT(IoRemoveShareAccess) {}
LC_IMPORT(IoDismountVolume) { ctx.r3.u64 = kStatusSuccess; }
LC_IMPORT(IoDismountVolumeByFileHandle) { ctx.r3.u64 = kStatusSuccess; }
LC_IMPORT(StfsCreateDevice) {
    LC_TRACE("io", "[io] StfsCreateDevice (unsupported) lr %08X", uint32_t(ctx.lr));
    ctx.r3.u64 = kStatusNotSupported;
}
LC_IMPORT(StfsControlDevice) { ctx.r3.u64 = kStatusNotSupported; }
LC_IMPORT(FscSetCacheElementCount) { ctx.r3.u64 = kStatusSuccess; }
