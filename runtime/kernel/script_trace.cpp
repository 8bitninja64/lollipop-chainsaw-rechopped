// UnrealScript call tracer: names the script functions the title runs (UE3 VM).
// Hooks UObject::CallFunction (script -> script and native -> script through the VM) and
// UObject::ProcessEvent (native -> script events), and names objects through GNames.
//   LOLLIPOP_SCRIPT_FILTER=<a>,<b>   log every call whose "Class Function" text contains a or b
//   LOLLIPOP_SCRIPT_LINECHECK=<name>  log the line checks (UWorld::SingleLineCheck) made while a
//                                    script function whose name contains <name> runs
//   control: scriptcount / scriptstop <file>   count calls in between, write them sorted
//            scriptlog <n>                    log the next n calls in order
#include "script_trace.h"
#include "option_menu.h"
#include "host/settings.h"
#include "host/trainer.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "kernel.h"
#include "../guest/host.h"

namespace lc::script {
namespace {

// Lollipop Chainsaw (default.xex a687f47d...) addresses.
constexpr uint32_t kNames = 0x83367208;  // TArray<FNameEntry*> GNames: entry name at +8
constexpr uint32_t kObjectOuter = 0x28, kObjectName = 0x2C, kObjectClass = 0x34;

std::atomic<bool> g_active{false};
std::mutex g_mutex;
bool g_counting = false;
int g_logRemaining = 0;
std::unordered_map<std::string, uint64_t> g_counts;
std::vector<std::string> g_filters;
std::string g_lineCheckFunction;
// Opt-in scalar results only; these functions return a four-byte float or UBOOL.
const bool g_results = [] {
    const char* value = getenv("LOLLIPOP_SCRIPT_RESULTS");
    return value && strcmp(value, "1") == 0;
}();
thread_local int t_inWatchedFunction = 0;

uint64_t traceTime() {
    return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

std::string nameText(uint32_t index, uint32_t number) {
    const uint32_t names = load32(kNames), count = load32(kNames + 4);
    if (index >= count) return "?";
    const uint32_t entry = load32(names + index * 4);
    if (!entry) return "?";
    std::string text;
    for (uint32_t i = 0; i < 64; ++i) {
        const char c = char(*memory->host(entry + 8 + i));
        if (!c) break;
        text += c;
    }
    if (number) text += "_" + std::to_string(number - 1);
    return text;
}

std::string objectName(uint32_t object) {
    if (!object) return "None";
    return nameText(load32(object + kObjectName), load32(object + kObjectName + 4));
}

// Outer.Name, e.g. Camera.UpdateCamera (the package is left out).
std::string functionName(uint32_t function) {
    const uint32_t outer = load32(function + kObjectOuter);
    return (outer ? objectName(outer) + "." : std::string()) + objectName(function);
}

// caller: the calling script function (FFrame::Node, +0x10) for VM calls, 0 for events.
void record(const char* kind, uint32_t object, uint32_t function, uint32_t caller) {
    if (!object || !function) return;
    std::string text = objectName(load32(object + kObjectClass)) + " " + functionName(function);
    std::lock_guard lock(g_mutex);
    if (g_counting) ++g_counts[text];
    bool log = false;
    if (g_logRemaining > 0) {
        --g_logRemaining;
        log = true;
    }
    for (const auto& filter : g_filters)
        if (text.find(filter) != std::string::npos) log = true;
    if (log)
        logf("[script] %s %s on %s%s%s [ms=%llu object=%08X function=%08X]", kind, text.c_str(), objectName(object).c_str(), caller ? " from " : "",
             caller ? functionName(caller).c_str() : "", (unsigned long long)traceTime(), object, function);
    if (!g_counting && g_logRemaining <= 0 && g_filters.empty()) g_active = false;
}

const bool g_initialized = [] {
    if (const char* filter = getenv("LOLLIPOP_SCRIPT_FILTER")) {
        std::string list = filter;
        for (size_t start = 0; start <= list.size();) {
            const size_t end = (std::min)(list.find(',', start), list.size());
            if (end > start) g_filters.push_back(list.substr(start, end - start));
            start = end + 1;
        }
        g_active = !g_filters.empty();
    }
    if (const char* name = getenv("LOLLIPOP_SCRIPT_LINECHECK")) g_lineCheckFunction = name;
    return true;
}();

float loadFloat(uint32_t address) {
    const uint32_t bits = load32(address);
    float value;
    memcpy(&value, &bits, 4);
    return value;
}

// Field of view ([graphics] field_of_view): Camera.GetFOVAngle's result is widened while a
// gameplay camera mode (ASH_CameraMode*.CalcCamera) ran recently, so cutscene cameras keep
// their framing. Scaling tan(fov / 2) widens the view like a wider screen and keeps zooms
// (aiming, effects) proportional. Functions are matched by name index (+0x2C) first.
struct FovHook {
    std::atomic<uint32_t> getFovName{UINT32_MAX}, calcCameraName{UINT32_MAX};
    std::atomic<uint64_t> lastResolve{0}, lastGameplayCamera{0};
    std::atomic<uint32_t> cameraGetFov{0};  // the UFunction Camera.GetFOVAngle, once seen
};
FovHook g_fov;

void resolveFovNames() {
    const uint64_t now = traceTime();
    if (now - g_fov.lastResolve.load(std::memory_order_relaxed) < 1000) return;
    g_fov.lastResolve = now;
    const uint32_t names = load32(kNames), count = load32(kNames + 4);
    for (uint32_t index = 0; index < count && index < 0x200000; ++index) {
        const uint32_t entry = load32(names + index * 4);
        if (!entry) continue;
        const char* text = reinterpret_cast<const char*>(memory->host(entry + 8));
        if (std::strcmp(text, "GetFOVAngle") == 0) g_fov.getFovName = index;
        else if (std::strcmp(text, "CalcCamera") == 0) g_fov.calcCameraName = index;
    }
}

void fovAfterCall(uint32_t function, uint32_t result) {
    const int percent = host::settings().fieldOfView;
    if (percent == 100 || !function) return;
    if (g_fov.getFovName.load(std::memory_order_relaxed) == UINT32_MAX ||
        g_fov.calcCameraName.load(std::memory_order_relaxed) == UINT32_MAX)
        resolveFovNames();
    const uint32_t name = load32(function + kObjectName);
    if (name == g_fov.calcCameraName.load(std::memory_order_relaxed)) {
        const uint32_t outer = load32(function + kObjectOuter);
        if (outer && objectName(outer).rfind("ASH_CameraMode", 0) == 0) g_fov.lastGameplayCamera = traceTime();
        return;
    }
    if (name != g_fov.getFovName.load(std::memory_order_relaxed) || !result) return;
    if (function != g_fov.cameraGetFov.load(std::memory_order_relaxed)) {
        const uint32_t outer = load32(function + kObjectOuter);
        if (!outer || objectName(outer) != "Camera") return;
        g_fov.cameraGetFov = function;
    }
    if (traceTime() - g_fov.lastGameplayCamera.load(std::memory_order_relaxed) > 250) return;
    const float fov = loadFloat(result);
    if (!(fov > 1.0f && fov < 170.0f)) return;
    constexpr float kHalfRadians = 3.14159265f / 360.0f;
    const float wider = std::atan(std::tan(fov * kHalfRadians) * (percent / 100.0f)) / kHalfRadians;
    const float clamped = (std::min)(wider, 170.0f);
    uint32_t bits;
    std::memcpy(&bits, &clamped, 4);
    store32(result, bits);
}

}  // namespace

bool watchesLineChecks() { return !g_lineCheckFunction.empty(); }

bool isWatchedFunction(uint32_t function) {
    return function && functionName(function).find(g_lineCheckFunction) != std::string::npos;
}

void logLineCheck(uint32_t hit, uint32_t source, uint32_t end, uint32_t start, uint32_t flags, uint32_t extent,
                  uint32_t result) {
    // FCheckResult: +4 Actor, +8 Location, +0x14 Normal, +0x20 Time, ... +0x30 Component.
    logf("[linecheck] %s from (%.0f %.0f %.0f) to (%.0f %.0f %.0f) extent (%.0f %.0f %.0f) flags %X source %s -> %s"
         " hit %s/%s at (%.0f %.0f %.0f) time %.3f",
         "", loadFloat(start), loadFloat(start + 4), loadFloat(start + 8), loadFloat(end), loadFloat(end + 4),
         loadFloat(end + 8), extent ? loadFloat(extent) : 0.0f, extent ? loadFloat(extent + 4) : 0.0f,
         extent ? loadFloat(extent + 8) : 0.0f, flags, objectName(source).c_str(), result ? "miss" : "HIT",
         objectName(load32(hit + 4)).c_str(), objectName(load32(hit + 0x30)).c_str(), loadFloat(hit + 8),
         loadFloat(hit + 12), loadFloat(hit + 16), loadFloat(hit + 0x20));
}

int& watchDepth() { return t_inWatchedFunction; }

void startCounting() {
    std::lock_guard lock(g_mutex);
    g_counts.clear();
    g_counting = true;
    g_active = true;
}

void stopCounting(const std::string& path) {
    std::vector<std::pair<std::string, uint64_t>> sorted;
    {
        std::lock_guard lock(g_mutex);
        g_counting = false;
        sorted.assign(g_counts.begin(), g_counts.end());
    }
    std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
    if (FILE* out = fopen(path.c_str(), "w")) {
        for (const auto& [text, count] : sorted) fprintf(out, "%10llu %s\n", (unsigned long long)count, text.c_str());
        fclose(out);
    }
    logf("[script] %zu distinct calls written to %s", sorted.size(), path.c_str());
}

void logNext(int count) {
    std::lock_guard lock(g_mutex);
    g_logRemaining = count;
    g_active = true;
}

}  // namespace lc::script

using namespace lc;

namespace {
const bool tracePrimitives = [] {
    const char* value = getenv("LOLLIPOP_PRIMITIVE_TRACE");
    return value && strcmp(value, "1") == 0;
}();

// Scene-info +8 is the component. Sample each skeletal component once per second
// at each point, retaining a rendered mesh as a control for the player's mesh.
void primitiveTrace(const char* stage, uint32_t scene, uint32_t value) {
    if (!scene) return;
    const uint32_t component = load32(scene + 8);
    if (!component || script::objectName(load32(component + 0x34)) != "SkeletalMeshComponent") return;
    thread_local std::unordered_map<std::string, uint64_t> last;
    const auto key = std::string(stage) + std::to_string(component);
    const uint64_t now = script::traceTime();
    if (last[key] && now - last[key] < 1000) return;
    last[key] = now;
    logf("[primitive] %s ms=%llu scene=%08X component=%08X owner=%s mesh=%s value=%08X submit=%.4f render=%.4f",
         stage, (unsigned long long)now, scene, component,
         script::objectName(load32(component + 0x28)).c_str(), script::objectName(component).c_str(),
         value, script::loadFloat(component + 0x1CC), script::loadFloat(component + 0x1D0));
}
void TracePrimitiveEntry(PPCRegister& primitive, PPCRegister& flag) {
    if (tracePrimitives) primitiveTrace("entry", load32(primitive.u32), flag.u32);
}
void TracePrimitiveRelevance(PPCRegister& primitive, PPCRegister& relevance) {
    if (tracePrimitives) primitiveTrace("relevance", load32(primitive.u32), load32(relevance.u32));
}
void TracePrimitiveVisible(PPCRegister& scene, PPCRegister& stack) {
    if (tracePrimitives) primitiveTrace("visible", scene.u32, load32(stack.u32 + 380));
}
LC_MIDASM_HOOK2(TracePrimitiveEntry);
LC_MIDASM_HOOK2(TracePrimitiveRelevance);
LC_MIDASM_HOOK2(TracePrimitiveVisible);
} // namespace

// UObject::CallFunction(FFrame& stack, void* result, UFunction* function)
LC_OVERRIDE(8227D538) {
    const uint32_t object = ctx.r3.u32, function = ctx.r6.u32, result = ctx.r5.u32;
    const std::string resultName = script::g_results && function && result ? script::functionName(function) : "";
    const bool scalarResult = resultName == "AudioComponent.IsPlaying" ||
        resultName == "ASH_CameraModeOverShoulder.CalcCameraDist" ||
        resultName == "ASH_CameraModeOverShoulder.UpdateAndGetParams";
    const uint32_t caller = scalarResult && ctx.r4.u32 ? load32(ctx.r4.u32 + 0x10) : 0;
    if (script::g_active.load(std::memory_order_relaxed)) script::record("call", ctx.r3.u32, ctx.r6.u32, ctx.r4.u32 ? load32(ctx.r4.u32 + 0x10) : 0);
    const bool watched = script::watchesLineChecks() && script::isWatchedFunction(ctx.r6.u32);
    if (watched) ++script::watchDepth();
    __imp__sub_8227D538(ctx, base);
    if (watched) --script::watchDepth();
    trainer::afterScript(object, function, result);
    script::fovAfterCall(function, result);
    if (scalarResult)
        logf("[script-result] ms=%llu object=%08X function=%08X %s caller=%08X result=%08X bits=%08X float=%.9g",
             (unsigned long long)script::traceTime(), object, function, resultName.c_str(), caller, result,
             load32(result), script::loadFloat(result));
}

// UWorld::SingleLineCheck(FCheckResult& hit, AActor* source, const FVector& end, const FVector& start,
// DWORD flags, const FVector& extent, ...): returns 0 on a hit.
LC_OVERRIDE(82572130) {
    if (script::watchDepth() <= 0) {
        __imp__sub_82572130(ctx, base);
        return;
    }
    const uint32_t hit = ctx.r4.u32, source = ctx.r5.u32, end = ctx.r6.u32, start = ctx.r7.u32, flags = ctx.r8.u32,
                   extent = ctx.r9.u32;
    __imp__sub_82572130(ctx, base);
    script::logLineCheck(hit, source, end, start, flags, extent, ctx.r3.u32);
}

// UObject::ProcessEvent(UFunction* function, void* parameters, void* result)
LC_OVERRIDE(8227DC30) {
    trainer::beforeScript(ctx.r3.u32, ctx.r4.u32, ctx.r5.u32);
    // Options > Recomp Settings (option_menu.cpp): the page's PlayMenuSoundCue calls and the
    // ASHUS_GetGameBGMVolume answering its queries. Each event name is compared as text once
    // (names checked so far, by GNames index).
    static std::atomic<uint32_t> soundCueName{UINT32_MAX}, queryAnswerName{UINT32_MAX};
    const uint32_t menuFunction = ctx.r4.u32, menuParams = ctx.r5.u32;
    const uint32_t menuName = menuFunction ? load32(menuFunction + 0x2C) : UINT32_MAX;
    if (menuFunction && option_menu::enabled() && menuName < (1u << 22) &&
        (soundCueName.load(std::memory_order_relaxed) == UINT32_MAX ||
         queryAnswerName.load(std::memory_order_relaxed) == UINT32_MAX)) {
        static std::vector<uint8_t> checked;
        static std::mutex checkedMutex;
        std::lock_guard<std::mutex> lock(checkedMutex);
        if (checked.size() <= menuName) checked.resize(menuName + 1024);
        if (!checked[menuName]) {
            checked[menuName] = 1;
            const std::string name = script::objectName(menuFunction);
            if (name == "PlayMenuSoundCue") soundCueName = menuName;
            if (name == "ASHUS_GetGameBGMVolume") queryAnswerName = menuName;
        }
    }
    const bool menuQueryAnswer = menuFunction && menuName == queryAnswerName.load(std::memory_order_relaxed);
    if (menuFunction && menuName == soundCueName.load(std::memory_order_relaxed) && option_menu::beforeSoundCue(menuParams))
        return;
    const uint32_t trainerObject = ctx.r3.u32, trainerFunction = ctx.r4.u32, trainerParams = ctx.r5.u32;
    if (script::g_active.load(std::memory_order_relaxed)) script::record("event", ctx.r3.u32, ctx.r4.u32, 0);
    __imp__sub_8227DC30(ctx, base);
    if (menuQueryAnswer) option_menu::afterQueryAnswer(menuParams);
    trainer::afterScript(trainerObject, trainerFunction, trainerParams);
    // Native -> script PlayerTick runs on the game thread, after the pawn exists.
    // Match state overrides too; never cache a pawn across travel or respawn.
    static std::atomic<uint32_t> playerTickName{UINT32_MAX};
    const uint32_t functionNameIndex = trainerFunction ? load32(trainerFunction + 0x2C) : UINT32_MAX;
    if (trainerFunction && playerTickName.load(std::memory_order_relaxed) == UINT32_MAX &&
        script::objectName(trainerFunction) == "PlayerTick") playerTickName = functionNameIndex;
    if (trainerObject && trainerFunction && functionNameIndex == playerTickName.load(std::memory_order_relaxed)) {
        auto isA = [](uint32_t object, const char* name) {
            uint32_t cls = load32(object + 0x34);
            for (int depth = 0; cls && depth < 32; ++depth, cls = load32(cls + 0x40))
                if (script::objectName(cls) == name) return true;
            return false;
        };
        if (isA(trainerObject, "ASH_PlayerController") && load32(trainerObject + 0x380)) {
            const uint32_t pawn = load32(trainerObject + 0x1DC);
            if (pawn && load32(pawn + 0x1F8) == trainerObject && isA(pawn, "ASH_JulietPawn"))
                trainer::tick(pawn);
        }
    }
}

// UObject::ProcessInternal: script-call parameters have been evaluated into
// FFrame.Locals (+0x1C). This covers damage dispatched entirely inside the VM.
LC_OVERRIDE(8227DA48) {
    if (trainer::oneHit.load(std::memory_order_relaxed) && ctx.r4.u32) {
        const uint32_t fn = load32(ctx.r4.u32 + 0x10), locals = load32(ctx.r4.u32 + 0x1C);
        trainer::beforeScript(ctx.r3.u32, fn, locals);
    }
    __imp__sub_8227DA48(ctx, base);
}
