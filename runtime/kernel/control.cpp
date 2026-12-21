#include "control.h"

#include <windows.h>

#include <algorithm>
#include <utility>
#include <chrono>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>
#include <vector>

#include "kernel.h"
#include "script_trace.h"
#include "host/trainer.h"

namespace lc::control {
namespace {

using Clock = std::chrono::steady_clock;

struct Controller {
    std::mutex mutex;
    std::string path;
    std::streamoff offset = 0;
    Clock::time_point nextPoll{};
    std::deque<std::string> queue;  // commands waiting for a delay to pass
    Clock::time_point resumeAt{};
    Clock::time_point releaseAt{};  // end of a tap
    uint32_t held = 0, tapped = 0;  // buttons; bit 16 LT, bit 17 RT (fully pressed)
    int16_t thumbs[4] = {};
    std::string screenshot;
    int burstRemaining = 0, burstIndex = 0;  // consecutive frames still to save
    std::string burstDirectory;
    std::set<std::string> flags;
    uint64_t captureShader = 0;
    bool manualInput = false;
    uint64_t omittedShader = 0;
};

void poll();

Controller& controller() {
    static Controller* instance = [] {
        auto* result = new Controller;
        char value[MAX_PATH]{};
        if (GetEnvironmentVariableA("LOLLIPOP_CONTROL", value, sizeof(value))) result->path = value;
        return result;
    }();
    // Commands also run while the title does not read the pad yet (boot, loading hangs).
    static const bool ticking = [] {
        if (!instance->path.empty())
            std::thread([] {
                for (;;) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(30));
                    poll();
                }
            }).detach();
        return true;
    }();
    (void)ticking;
    return *instance;
}

uint32_t parseButtons(const std::string& names) {
    static const std::pair<const char*, uint32_t> buttons[] = {
        {"up", 0x0001}, {"down", 0x0002}, {"left", 0x0004}, {"right", 0x0008}, {"start", 0x0010},
        {"back", 0x0020}, {"ls", 0x0040}, {"rs", 0x0080}, {"lb", 0x0100}, {"rb", 0x0200},
        {"a", 0x1000}, {"b", 0x2000}, {"x", 0x4000}, {"y", 0x8000}, {"lt", 0x10000}, {"rt", 0x20000}};
    uint32_t mask = 0;
    std::stringstream stream(names);
    std::string name;
    while (std::getline(stream, name, '+'))
        for (const auto& [label, bit] : buttons)
            if (name == label) mask |= bit;
    return mask;
}

int16_t axis(double value) {
    if (value > 1) value = 1;
    if (value < -1) value = -1;
    return int16_t(value * 32767);
}

// Address expressions for peek/watchw: hex, '*addr+off' (through the pointer at addr), or
// pointer chains 'addr>off>off...' (each '>' loads the word at the current address, then
// adds the hex offset).
uint32_t guestAddress(const std::string& text) {
    const bool deref = !text.empty() && text[0] == '*';
    char* end = nullptr;
    uint32_t address = uint32_t(strtoul(text.c_str() + (deref ? 1 : 0), &end, 16));
    if (deref) address = lc::load32(address);
    while (end && *end) {
        if (*end == '>') address = lc::load32(address);
        else if (*end != '+') break;
        address += uint32_t(strtoul(end + 1, &end, 16));
    }
    return address;
}

bool closeTo(float actual, float wanted) {
    return std::fabs(actual - wanted) <= 1e-4f * (std::max)(1.0f, std::fabs(wanted));
}

// The region of guest memory holding address: where it ends (clipped to end) and whether
// it can be read.
bool readableRegion(const uint8_t* base, uint64_t address, uint64_t end, uint64_t& regionEnd, bool& readable) {
#ifdef _WIN32
    MEMORY_BASIC_INFORMATION info{};
    if (!VirtualQuery(base + address, &info, sizeof(info))) return false;
    regionEnd = (std::min)(end, uint64_t(static_cast<const uint8_t*>(info.BaseAddress) + info.RegionSize - base));
    readable = info.State == MEM_COMMIT &&
               (info.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE)) &&
               !(info.Protect & PAGE_GUARD);
    return true;
#else
    // /proc/self/maps lists mappings in address order with their permissions.
    FILE* maps = fopen("/proc/self/maps", "r");
    if (!maps) return false;
    const uintptr_t host = uintptr_t(base + address);
    uintptr_t next = uintptr_t(base + end);
    readable = false;
    char line[512];
    while (fgets(line, sizeof(line), maps)) {
        unsigned long long first = 0, last = 0;
        char permissions[8]{};
        if (sscanf(line, "%llx-%llx %7s", &first, &last, permissions) != 3) continue;
        if (last <= host) continue;
        if (first <= host) {
            readable = permissions[0] == 'r';
            next = (std::min)(next, uintptr_t(last));
        } else {
            next = (std::min)(next, uintptr_t(first));  // a gap up to the next mapping
        }
        break;
    }
    fclose(maps);
    regionEnd = (std::min)(end, uint64_t(next - uintptr_t(base)));
    return regionEnd > address;
#endif
}

// Scans committed guest memory (heap, stacks, image, physical) for big-endian floats.
void findFloats(const std::vector<float>& values) {
    const uint8_t* base = lc::memory->base();
    int found = 0;
    for (const auto [begin, end] : {std::pair{0x10000000u, 0x7F000000u}, std::pair{0x80000000u, 0xA0000000u},
                                    std::pair{0xA0000000u, 0xC0000000u}}) {
        for (uint64_t address = begin; address < end && found < 32;) {
            uint64_t regionEnd;
            bool readable;
            if (!readableRegion(base, address, end, regionEnd, readable)) break;
            if (readable) {
                for (uint64_t at = address; at + values.size() * 4 <= regionEnd && found < 32; at += 4) {
                    size_t i = 0;
                    for (; i < values.size(); ++i) {
                        const uint32_t bits = _byteswap_ulong(*reinterpret_cast<const uint32_t*>(base + at + i * 4));
                        float value;
                        std::memcpy(&value, &bits, 4);
                        if (!closeTo(value, values[i])) break;
                    }
                    if (i == values.size()) {
                        logf("[control] findf match at %08X", uint32_t(at));
                        ++found;
                    }
                }
            }
            address = regionEnd;
        }
    }
    logf("[control] findf done: %d matches", found);
}

// Runs queued commands until one asks for a delay. Called with the mutex held.
void execute(Controller& c, Clock::time_point now) {
    while (!c.queue.empty() && now >= c.resumeAt && now >= c.releaseAt) {
        const std::string line = c.queue.front();
        std::stringstream stream(line);
        std::string command;
        stream >> command;
        // One screenshot per presented frame: later commands wait for a pending one.
        if (!c.screenshot.empty()) break;
        c.queue.pop_front();
        if (command.empty() || command[0] == '#') continue;
        logf("[control] %s", line.c_str());
        if (command == "press") {
            std::string names;
            int ms = 150;
            stream >> names >> ms;
            c.tapped = parseButtons(names);
            c.releaseAt = now + std::chrono::milliseconds(ms);
            // Leave the pad idle briefly so consecutive taps register as separate presses.
            c.resumeAt = c.releaseAt + std::chrono::milliseconds(100);
        } else if (command == "hold") {
            std::string names;
            stream >> names;
            c.held |= parseButtons(names);
        } else if (command == "release") {
            c.held = c.tapped = 0;
            for (auto& thumb : c.thumbs) thumb = 0;
        } else if (command == "stick") {
            double values[4] = {};
            for (auto& value : values) stream >> value;
            for (int i = 0; i < 4; ++i) c.thumbs[i] = axis(values[i]);
        } else if (command == "wait") {
            int ms = 0;
            stream >> ms;
            c.resumeAt = now + std::chrono::milliseconds(ms);
        } else if (command == "shot") {
            // The rest of the line: paths may contain spaces.
            std::getline(stream >> std::ws, c.screenshot);
        } else if (command == "captureps") {
            stream >> std::hex >> c.captureShader;
        } else if (command == "omitps") {
            uint64_t shader = 0;
            if (stream >> std::hex >> shader) {
                c.omittedShader = shader;
                c.flags.insert("omitps");
            }
        } else if (command == "burst") {
            stream >> c.burstRemaining >> c.burstDirectory;
            c.burstIndex = 0;
        } else if (command == "manual") {
            c.manualInput = true;
            c.held = c.tapped = 0;
            std::fill(std::begin(c.thumbs), std::end(c.thumbs), 0);
        } else if (command == "traceframe" || command == "dumpframe" || command == "profile" || command == "blackwatch" || command == "capturefx" || command == "resolvebias" || command == "coloralias" || command == "shadowgrid" || command == "prepareshaders") {
            c.flags.insert(command);
        } else if (command == "peek") {
            // peek [*]<hex address>[+<hex offset>] [words]: logs guest words; '*' reads a pointer first.
            std::string where;
            int words = 4;
            stream >> where >> words;
            const uint32_t address = guestAddress(where);
            for (int i = 0; i < words; i += 8) {
                std::string text;
                for (int j = i; j < words && j < i + 8; ++j) {
                    char word[12];
                    snprintf(word, sizeof(word), " %08X", lc::load32(address + uint32_t(j) * 4));
                    text += word;
                }
                logf("[control] peek %08X:%s", address + uint32_t(i) * 4, text.c_str());
            }
        } else if (command == "poke") {
            // poke <address as for peek> <hex word>...: writes guest words (testing aid).
            std::string where;
            stream >> where;
            uint32_t address = guestAddress(where);
            for (std::string word; stream >> word; address += 4) lc::store32(address, uint32_t(strtoul(word.c_str(), nullptr, 16)));
        } else if (command == "list") {
            // list <hex head> <hex next offset> [words]: walks a linked list from *head,
            // logging each node's first words.
            std::string head, next;
            int words = 16;
            stream >> head >> next >> words;
            const uint32_t nextOffset = uint32_t(strtoul(next.c_str(), nullptr, 16));
            uint32_t node = lc::load32(uint32_t(strtoul(head.c_str(), nullptr, 16)));
            for (int count = 0; node && count < 64; ++count, node = lc::load32(node + nextOffset)) {
                std::string text;
                for (int j = 0; j < words; ++j) {
                    char word[12];
                    snprintf(word, sizeof(word), " %08X", lc::load32(node + uint32_t(j) * 4));
                    text += word;
                }
                logf("[control] node %08X:%s", node, text.c_str());
            }
        } else if (command == "findf") {
            // findf <float> [<float>...]: logs guest addresses holding these consecutive floats.
            std::vector<float> values;
            for (float value; stream >> value;) values.push_back(value);
            if (!values.empty()) findFloats(values);
        } else if (command == "countstart") {
            lc::startEntryCounts();
        } else if (command == "countstop") {
            std::string path;
            stream >> path;
            lc::stopEntryCounts(path);
        } else if (command == "watchw") {
            // watchw <hex address>: logs the guest code writing those 4 bytes.
            std::string where;
            stream >> where;
            lc::watchGuestWrites(guestAddress(where));
        } else if (command == "protect") {
            // protect <hex address>: page protection instead of debug registers; logs every write
            // to those 32 bytes from any thread, including host code (Windows only).
            std::string where;
            stream >> where;
            lc::protectGuestWrites(guestAddress(where));
        } else if (command == "scriptcount") {
            lc::script::startCounting();
        } else if (command == "trainer") {
            std::string option; int enabled = 0;
            stream >> option >> enabled;
            if (option == "health") trainer::health = enabled != 0;
            else if (option == "special") trainer::special = enabled != 0;
            else if (option == "heal") trainer::request(trainer::Heal);
            else if (option == "fill") trainer::request(trainer::Special);
            else if (option == "money") trainer::money = enabled != 0;
            else if (option == "tickets") trainer::tickets = enabled != 0;
            else if (option == "onehit") trainer::oneHit = enabled != 0;
            else if (option == "stages") trainer::stages = enabled != 0;
            else if (option == "funds") trainer::request(trainer::Funds);
            else if (option == "upgrades") trainer::request(trainer::Upgrades);
            else if (option == "techniques") trainer::request(trainer::Techniques);
            else if (option == "shop") trainer::request(trainer::Shop);
            else if (option == "cosmetics") trainer::request(trainer::Cosmetics);
            else if (option == "select") trainer::request(trainer::StageSelect);
            else if (option == "off") trainer::disable();
            const auto state = trainer::status();
            logf("[trainer] status ready=%d health=%d/%d special=%d/%d switches=%d,%d", state.ready,
                 state.health, state.healthMax, state.special, state.specialMax, int(trainer::health.load()), int(trainer::special.load()));
            logf("[trainer] inventory gold=%d platinum=%d tickets=%d economy=%d", state.gold, state.platinum, state.nick, state.economy);
        } else if (command == "scriptstop") {
            std::string path;
            std::getline(stream >> std::ws, path);
            lc::script::stopCounting(path);
        } else if (command == "scriptlog") {
            int count = 200;
            stream >> count;
            lc::script::logNext(count);
        } else if (command == "threads") {
            dumpThreads();
        } else if (command == "dump") {
            // dump <hex address> <hex size> <file>: raw guest memory (big-endian as stored);
            // pages that are not committed are written as zeros.
            std::string where, size, path;
            stream >> where >> size;
            std::getline(stream >> std::ws, path);
            const uint32_t address = guestAddress(where), bytes = uint32_t(strtoul(size.c_str(), nullptr, 16));
            if (FILE* out = fopen(path.c_str(), "wb")) {
                static const uint8_t zeros[4096] = {};
                for (uint32_t offset = 0; offset < bytes; offset += 4096) {
                    const uint32_t chunk = (std::min)(4096u, bytes - offset);
                    const uint8_t* source = lc::memory->host(address + offset);
#ifdef _WIN32
                    MEMORY_BASIC_INFORMATION info{};
                    const bool readable = VirtualQuery(source, &info, sizeof(info)) && info.State == MEM_COMMIT &&
                                          !(info.Protect & (PAGE_NOACCESS | PAGE_GUARD));
#else
                    const bool readable = true;
#endif
                    fwrite(readable ? source : zeros, 1, chunk, out);
                }
                fclose(out);
                logf("[control] dumped %08X+%X to %s", address, bytes, path.c_str());
            }
        } else if (command == "clock") {
            // clock: logs host milliseconds since the first command (timing measurements).
            static const Clock::time_point start = now;
            logf("[control] clock %.1f", std::chrono::duration<double, std::milli>(now - start).count());
        } else if (command == "quit") {
            logf("[control] quitting");
            fflush(nullptr);
            ExitProcess(0);
        } else {
            logf("[control] unknown command '%s'", command.c_str());
        }
    }
    if (now >= c.releaseAt) c.tapped = 0;
}

void poll() {
    auto& c = controller();
    if (c.path.empty()) return;
    std::lock_guard lock(c.mutex);
    const auto now = Clock::now();
    if (now >= c.nextPoll) {
        c.nextPoll = now + std::chrono::milliseconds(30);
        std::ifstream file(c.path, std::ios::binary);
        if (file) {
            file.seekg(0, std::ios::end);
            const std::streamoff size = file.tellg();
            if (size < c.offset) c.offset = 0;  // file was recreated
            // Only whole lines are consumed.
            file.seekg(c.offset);
            std::string text(size_t(size - c.offset), '\0');
            file.read(text.data(), std::streamsize(text.size()));
            const size_t last = text.rfind('\n');
            if (last != std::string::npos) {
                std::stringstream lines(text.substr(0, last));
                std::string line;
                while (std::getline(lines, line)) {
                    if (!line.empty() && line.back() == '\r') line.pop_back();
                    c.queue.push_back(line);
                }
                c.offset += std::streamoff(last + 1);
            }
        }
    }
    execute(c, now);
}

}  // namespace

bool active() { return !controller().path.empty(); }

bool overridesPad() {
    auto& c = controller();
    std::lock_guard lock(c.mutex);
    return !c.path.empty() && !c.manualInput;
}

PadState pad() {
    poll();
    auto& c = controller();
    std::lock_guard lock(c.mutex);
    PadState state;
    const uint32_t pressed = c.held | c.tapped;
    state.buttons = uint16_t(pressed);
    state.leftTrigger = (pressed & 0x10000) ? 255 : 0;
    state.rightTrigger = (pressed & 0x20000) ? 255 : 0;
    for (int i = 0; i < 4; ++i) state.thumbs[i] = c.thumbs[i];
    return state;
}

std::string takeScreenshotRequest() {
    if (!active()) return {};
    poll();
    auto& c = controller();
    std::lock_guard lock(c.mutex);
    if (c.burstRemaining > 0) {
        --c.burstRemaining;
        char name[32];
        snprintf(name, sizeof(name), "/burst_%05d.bmp", c.burstIndex++);
        return c.burstDirectory + name;
    }
    return std::exchange(c.screenshot, std::string{});
}

bool takeFlag(const std::string& name) {
    if (!active()) return false;
    auto& c = controller();
    std::lock_guard lock(c.mutex);
    return c.flags.erase(name) != 0;
}

uint64_t takeCaptureShader() {
    auto& c = controller();
    std::lock_guard lock(c.mutex);
    return std::exchange(c.captureShader, uint64_t(0));
}

bool takeOmittedShader(uint64_t& shader) {
    auto& c = controller();
    std::lock_guard lock(c.mutex);
    if (!c.flags.erase("omitps")) return false;
    shader = c.omittedShader;
    return true;
}

}  // namespace lc::control
