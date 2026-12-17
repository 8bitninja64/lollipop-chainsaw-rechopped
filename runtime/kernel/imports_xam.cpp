// XAM imports: user profile, content (saves), system UI, notifications, input.
// One local profile is signed in on controller 0; online features are absent.
#include "kernel.h"
#include "control.h"
#include "host/gamepad.h"
#include "host/overlay.h"
#include "host/input.h"
#include "filesystem.h"
#include "guest/host.h"
#include "host/settings.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fstream>
#ifdef _WIN32
#include <xinput.h>
#endif

using namespace lc;

namespace {

constexpr uint64_t kXuid = 0xE000000054454E43ull;  // offline-style XUID
constexpr uint32_t kHardDrive = 1;                 // the only storage device
constexpr uint32_t kContentDataSize = 0x134;       // XCONTENT_DATA

// XOVERLAPPED: result +0, length +4, context +8, event handle +0xC,
// completion routine +0x10, routine context +0x14, extended error +0x18.
uint32_t complete(uint32_t overlapped, uint32_t result, uint32_t length = 0) {
    if (!overlapped) return result;
    store32(overlapped + 0x00, result);
    store32(overlapped + 0x04, length);
    store32(overlapped + 0x18, result);
    if (const uint32_t event = load32(overlapped + 0x0C)) {
        auto object = lookupHandle(event);
        if (object && object->dispatcher) setEvent(object->dispatcher);
    }
    if (const uint32_t routine = load32(overlapped + 0x10))
        queueApc(currentThread(), Apc{routine, {result, length, overlapped}});
    return kErrorIoPending;
}

uint32_t stackArgument(const PPCContext& ctx, int index) {
    // Ninth and later arguments: low word of each 8-byte parameter slot.
    return load32(ctx.r1.u32 + 0x54 + uint32_t(index - 8) * 8);
}

void writeWide(uint32_t address, const std::u16string& text, uint32_t capacity) {
    const uint32_t count = (std::min)(uint32_t(text.size()), capacity - 1);
    for (uint32_t i = 0; i < count; ++i) store16(address + i * 2, uint16_t(text[i]));
    store16(address + count * 2, 0);
}

std::string hex32(uint32_t value) {
    char text[9];
    snprintf(text, sizeof(text), "%08X", value);
    return text;
}

// ---- Content ----------------------------------------------------------------
// Content packages are folders: <user>/content/<type>/<file name>.

std::filesystem::path contentRoot(uint32_t contentType) {
    return userDirectory() / "content" / hex32(contentType);
}

std::string contentFileName(uint32_t contentData) {
    return std::string(memory->host<const char>(contentData + 0x108),
                       strnlen(memory->host<const char>(contentData + 0x108), 42));
}

struct EnumeratorObject : KernelObject {
    EnumeratorObject() : KernelObject(Kind::Enumerator) {}
    std::vector<std::vector<uint8_t>> items;  // raw guest records
    size_t cursor = 0;
    uint32_t itemSize = 0;
};

// ---- Notifications ----------------------------------------------------------

struct ListenerObject : KernelObject {
    ListenerObject() : KernelObject(Kind::NotifyListener) {}
    std::mutex mutex;
    std::deque<std::pair<uint32_t, uint32_t>> queue;
    uint64_t areas = 0;
};
std::mutex listenerMutex;
std::vector<std::weak_ptr<ListenerObject>> listeners;

void postNotification(ListenerObject& listener, uint32_t id, uint32_t parameter) {
    std::lock_guard lock(listener.mutex);
    listener.queue.emplace_back(id, parameter);
    setEvent(listener.dispatcher);
}

// System UI (guide screens) opens and closes at once here, but titles pause while it is
// up and wait for the XN_SYS_UI notification saying it closed.
void notifySystemUi() {
    std::lock_guard lock(listenerMutex);
    for (const auto& weak : listeners)
        if (auto listener = weak.lock(); listener && (listener->areas & 1)) {
            postNotification(*listener, 0x00000009, 1);  // XN_SYS_UI: shown
            postNotification(*listener, 0x00000009, 0);  // XN_SYS_UI: hidden
        }
}

// ---- Profile settings ----------------------------------------------------------
// Setting ids encode type (bits 28-31) and size (bits 16-27).

std::filesystem::path settingPath(uint32_t id) { return userDirectory() / "profile" / (hex32(id) + ".bin"); }

bool loadSetting(uint32_t id, std::vector<uint8_t>& data) {
    std::ifstream file(settingPath(id), std::ios::binary);
    if (!file) return false;
    data.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    return true;
}

bool defaultSetting(uint32_t id, uint32_t& value) {
    switch (id) {
    case 0x10040002: value = 0; return true;  // Y axis inversion
    case 0x10040003: value = 3; return true;  // controller vibration on
    case 0x10040012: value = 0; return true;  // gamer zone
    case 0x10040015: value = 0; return true;  // difficulty
    case 0x10040018: value = 0; return true;  // control sensitivity
    case 0x1004001D: value = 1; return true;  // auto aim
    case 0x1004001E: value = 1; return true;  // auto center
    case 0x1004001F: value = 0; return true;  // movement control
    case 0x10040024: value = 0; return true;  // camera inversion
    case 0x10040034: value = 0; return true;  // car transmission
    default: return false;
    }
}

}  // namespace

// ---- Memory -------------------------------------------------------------------------

LC_IMPORT(XamAlloc) {
    // (flags, size, address*)
    const uint32_t address = memory->allocateVirtual((std::max)(ctx.r4.u32, 1u), 0x1000);
    store32(ctx.r5.u32, address);
    ctx.r3.u64 = address ? 0 : 0x8007000E;  // E_OUTOFMEMORY
}
LC_IMPORT(XamFree) { memory->free(ctx.r3.u32); ctx.r3.u64 = 0; }

// ---- Users --------------------------------------------------------------------------

LC_IMPORT(XamUserGetSigninState) { ctx.r3.u64 = ctx.r3.u32 == 0 ? 1 : 0; }  // signed in locally

LC_IMPORT(XamUserGetXUID) {
    // (user, typeMask, xuid*)
    if (ctx.r3.u32 != 0) { ctx.r3.u64 = kErrorNoSuchUser; return; }
    store64(ctx.r5.u32, kXuid);
    ctx.r3.u64 = kErrorSuccess;
}

LC_IMPORT(XamUserGetName) {
    // (user, buffer, length)
    if (ctx.r3.u32 != 0) { ctx.r3.u64 = kErrorNoSuchUser; return; }
    const char name[] = "Player";
    const uint32_t count = (std::min<uint32_t>)(ctx.r5.u32, sizeof(name));
    std::memcpy(memory->host(ctx.r4.u32), name, count);
    if (count) *memory->host(ctx.r4.u32 + count - 1) = 0;
    ctx.r3.u64 = kErrorSuccess;
}

LC_IMPORT(XamUserCheckPrivilege) {
    // (user, privilege, result*). Online privileges are not available.
    store32(ctx.r5.u32, 0);
    ctx.r3.u64 = ctx.r3.u32 == 0 ? kErrorSuccess : kErrorNoSuchUser;
}

LC_IMPORT(XamUserAreUsersFriends) {
    // (user, xuids*, count, result*, overlapped)
    if (ctx.r6.u32) store32(ctx.r6.u32, 0);
    ctx.r3.u64 = complete(ctx.r7.u32, kErrorSuccess);
}

LC_IMPORT(XamUserCreateStatsEnumerator) {
    // Leaderboards need Xbox Live.
    ctx.r3.u64 = kErrorFunctionFailed;
}

LC_IMPORT(XamUserReadProfileSettings) {
    // (titleId, user, xuidCount, xuids*, settingCount, settingIds*, bufferSize*, buffer, overlapped)
    const uint32_t user = ctx.r4.u32, count = ctx.r7.u32, ids = ctx.r8.u32;
    const uint32_t sizePtr = ctx.r9.u32, buffer = ctx.r10.u32, overlapped = stackArgument(ctx, 8);
    if (user != 0) { ctx.r3.u64 = complete(overlapped, kErrorNoSuchUser); return; }
    uint32_t required = 8 + count * 0x28;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t id = load32(ids + i * 4);
        const uint32_t type = id >> 28;
        if (type == 4 || type == 6) required += (id >> 16) & 0xFFF;
    }
    if (!buffer || load32(sizePtr) < required) {
        store32(sizePtr, required);
        ctx.r3.u64 = kErrorInsufficientBuffer;
        return;
    }
    std::memset(memory->host(buffer), 0, required);
    // XUSER_READ_PROFILE_SETTING_RESULT { count; settings* } then settings.
    store32(buffer, count);
    const uint32_t settings = buffer + 8;
    store32(buffer + 4, settings);
    uint32_t data = settings + count * 0x28;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t id = load32(ids + i * 4), entry = settings + i * 0x28;
        const uint32_t type = id >> 28, size = (id >> 16) & 0xFFF;
        store32(entry + 0x00, 0);            // source: none
        store32(entry + 0x04, user);
        store32(entry + 0x10, id);
        *memory->host(entry + 0x18) = uint8_t(type);
        std::vector<uint8_t> stored;
        uint32_t value;
        if ((type == 4 || type == 6) && loadSetting(id, stored)) {
            const uint32_t bytes = (std::min)(uint32_t(stored.size()), size);
            std::memcpy(memory->host(data), stored.data(), bytes);
            store32(entry + 0x00, 2);        // source: title
            store32(entry + 0x20, bytes);
            store32(entry + 0x24, data);
        } else if (type == 4 || type == 6) {
            // Never written: XAM reports the setting as default with no data, and titles
            // then apply their own defaults. Lollipop Chainsaw checks for source 1 before setting up
            // its default button layout and volumes; source 0 made it copy zeros (every
            // button "Item", volume 0).
            store32(entry + 0x00, 1);        // source: default
            store32(entry + 0x20, 0);
            store32(entry + 0x24, data);
        } else if (defaultSetting(id, value)) {
            store32(entry + 0x00, 1);        // source: default
            store32(entry + 0x20, value);
        }
        if (type == 4 || type == 6) data += size;
        LC_TRACE("xam", "[xam] read profile setting %08X source %u", id, load32(entry));
    }
    ctx.r3.u64 = complete(overlapped, kErrorSuccess);
}

LC_IMPORT(XamUserWriteProfileSettings) {
    // (titleId, user, settingCount, settings*, overlapped)
    const uint32_t count = ctx.r5.u32, settings = ctx.r6.u32, overlapped = ctx.r7.u32;
    std::filesystem::create_directories(userDirectory() / "profile");
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t entry = settings + i * 0x28;
        const uint32_t id = load32(entry + 0x10), type = *memory->host(entry + 0x18);
        if (type != 4 && type != 6) continue;
        const uint32_t size = load32(entry + 0x20), pointer = load32(entry + 0x24);
        std::ofstream file(settingPath(id), std::ios::binary | std::ios::trunc);
        file.write(memory->host<const char>(pointer), size);
        LC_TRACE("xam", "[xam] wrote profile setting %08X (%u bytes)", id, size);
    }
    ctx.r3.u64 = complete(overlapped, kErrorSuccess);
}

// ---- Content --------------------------------------------------------------------------

LC_IMPORT(XamContentCreate) {
    // (user, rootName, contentData*, flags, disposition*, license*, overlapped)
    const std::string root = loadString(ctx.r4.u32);
    const uint32_t contentData = ctx.r5.u32, flags = ctx.r6.u32;
    const uint32_t dispositionPtr = ctx.r7.u32, licensePtr = ctx.r8.u32, overlapped = ctx.r9.u32;
    const uint32_t contentType = load32(contentData + 4);
    const auto folder = contentRoot(contentType) / std::filesystem::u8path(contentFileName(contentData));
    const bool exists = std::filesystem::is_directory(folder);
    // Low byte: 1 CREATE_NEW, 2 CREATE_ALWAYS, 3 OPEN_EXISTING, 4 OPEN_ALWAYS, 5 TRUNCATE_EXISTING
    const uint32_t mode = flags & 0xFF;
    uint32_t result = kErrorSuccess, disposition = exists ? 2 : 1;
    if ((mode == 3 || mode == 5) && !exists) result = kErrorPathNotFound;
    else if (mode == 1 && exists) result = kErrorAlreadyExists;
    if (result == kErrorSuccess) {
        if ((mode == 2 || mode == 5) && exists) std::filesystem::remove_all(folder);
        std::filesystem::create_directories(folder);
        mountDevice(root, folder);
        if (dispositionPtr) store32(dispositionPtr, disposition);
        if (licensePtr) store32(licensePtr, 0);
    }
    LC_TRACE("xam", "[xam] XamContentCreate %s device %08X type %08X '%s' flags %08X -> %u (lr %08X)", root.c_str(),
             load32(contentData), contentType, contentFileName(contentData).c_str(), flags, result, uint32_t(ctx.lr));
    ctx.r3.u64 = complete(overlapped, result);
}

LC_IMPORT(XamContentClose) {
    // (rootName, overlapped)
    unmountDevice(loadString(ctx.r3.u32));
    ctx.r3.u64 = complete(ctx.r4.u32, kErrorSuccess);
}

LC_IMPORT(XamContentCreateEnumerator) {
    // (user, deviceId, contentType, flags, maxItems, bufferSize*, handle*)
    const uint32_t deviceId = ctx.r4.u32, contentType = ctx.r5.u32, maxItems = ctx.r7.u32;
    LC_TRACE("xam", "[xam] XamContentCreateEnumerator device %08X type %08X flags %08X max %u", deviceId, contentType,
             ctx.r6.u32, maxItems);
    auto enumerator = std::make_shared<EnumeratorObject>();
    enumerator->itemSize = kContentDataSize;
    std::error_code error;
    if (deviceId == 0 || deviceId == kHardDrive) {
        for (const auto& entry : std::filesystem::directory_iterator(contentRoot(contentType), error)) {
            if (!entry.is_directory()) continue;
            std::vector<uint8_t> record(kContentDataSize, 0);
            auto put32 = [&](size_t offset, uint32_t value) {
                for (int i = 0; i < 4; ++i) record[offset + i] = uint8_t(value >> (24 - i * 8));
            };
            put32(0, kHardDrive);
            put32(4, contentType);
            const auto u8name = entry.path().filename().u8string();
            const std::string name(u8name.begin(), u8name.end());
            for (size_t i = 0; i < name.size() && i < 127; ++i) record[8 + i * 2 + 1] = uint8_t(name[i]);
            std::memcpy(record.data() + 0x108, name.data(), (std::min<size_t>)(name.size(), 41));
            enumerator->items.push_back(std::move(record));
        }
    }
    if (ctx.r8.u32) store32(ctx.r8.u32, maxItems * kContentDataSize);
    store32(ctx.r9.u32, createHandle(enumerator));
    ctx.r3.u64 = kErrorSuccess;
}

LC_IMPORT(XamEnumerate) {
    // (handle, flags, buffer, bufferSize, itemsReturned*, overlapped)
    auto enumerator = lookupHandleAs<EnumeratorObject>(ctx.r3.u32);
    if (!enumerator) { ctx.r3.u64 = kErrorInvalidParameter; return; }
    const uint32_t buffer = ctx.r5.u32, capacity = ctx.r6.u32 / (std::max)(enumerator->itemSize, 1u);
    uint32_t returned = 0;
    while (returned < capacity && enumerator->cursor < enumerator->items.size()) {
        const auto& item = enumerator->items[enumerator->cursor++];
        std::memcpy(memory->host(buffer + returned * enumerator->itemSize), item.data(), item.size());
        ++returned;
    }
    if (ctx.r7.u32) store32(ctx.r7.u32, returned);
    const uint32_t result = returned ? kErrorSuccess : kErrorNoMoreFiles;
    LC_TRACE("xam", "[xam] XamEnumerate handle %08X flags %08X size %X -> %u items, result %u, itemsPtr %08X overlapped %08X",
             ctx.r3.u32, ctx.r4.u32, ctx.r6.u32, returned, result, ctx.r7.u32, ctx.r8.u32);
    ctx.r3.u64 = complete(ctx.r8.u32, result, returned);
}

LC_IMPORT(XamContentGetCreator) {
    // (user, contentData*, isCreator*, xuid*, overlapped). Games use this to test
    // whether a package exists, so missing content must fail.
    const uint32_t contentData = ctx.r4.u32;
    const auto folder = contentRoot(load32(contentData + 4)) / std::filesystem::u8path(contentFileName(contentData));
    if (!std::filesystem::is_directory(folder)) {
        LC_TRACE("xam", "[xam] XamContentGetCreator '%s': not found", contentFileName(contentData).c_str());
        ctx.r3.u64 = complete(ctx.r7.u32, kErrorPathNotFound);
        return;
    }
    if (ctx.r5.u32) store32(ctx.r5.u32, 1);
    if (ctx.r6.u32) store64(ctx.r6.u32, kXuid);
    ctx.r3.u64 = complete(ctx.r7.u32, kErrorSuccess);
}

LC_IMPORT(XamContentGetDeviceData) {
    // (deviceId, XDEVICE_DATA*): id, type, total u64, free u64, name[28]
    LC_TRACE("xam", "[xam] XamContentGetDeviceData %08X", ctx.r3.u32);
    if (ctx.r3.u32 != kHardDrive) { ctx.r3.u64 = kErrorDeviceNotConnected; return; }
    const uint32_t data = ctx.r4.u32;
    std::memset(memory->host(data), 0, 0x50);
    store32(data + 0, kHardDrive);
    store32(data + 4, 1);  // hard drive
    store64(data + 8, 20ull << 30);
    store64(data + 16, 10ull << 30);
    writeWide(data + 24, u"Hard Drive", 28);
    ctx.r3.u64 = kErrorSuccess;
}

LC_IMPORT(XamContentGetDeviceState) {
    // (deviceId, overlapped)
    const uint32_t result = ctx.r3.u32 == kHardDrive ? kErrorSuccess : kErrorDeviceNotConnected;
    LC_TRACE("xam", "[xam] XamContentGetDeviceState %08X -> %u", ctx.r3.u32, result);
    ctx.r3.u64 = complete(ctx.r4.u32, result);
}

// (userIndex, XCONTENT_DATA*, image, imageSize, overlapped); the thumbnail is not kept.
LC_IMPORT(XamContentSetThumbnail) { ctx.r3.u64 = complete(ctx.r7.u32, kErrorSuccess); }

// ---- System UI: answered immediately --------------------------------------------------

LC_IMPORT(XamShowDeviceSelectorUI) {
    // (user, contentType, flags, totalRequested u64, deviceId*, overlapped)
    LC_TRACE("xam", "[xam] XamShowDeviceSelectorUI user %u type %08X flags %08X", ctx.r3.u32, ctx.r4.u32, ctx.r5.u32);
    store32(ctx.r7.u32, kHardDrive);
    notifySystemUi();
    ctx.r3.u64 = complete(ctx.r8.u32, kErrorSuccess);
}

LC_IMPORT(XamShowSigninUI) {
    notifySystemUi();
    ctx.r3.u64 = kErrorSuccess;
}
LC_IMPORT(XamShowGamerCardUIForXUID) { ctx.r3.u64 = complete(ctx.r5.u32, kErrorSuccess); }

namespace {
void answerMessageBox(PPCContext& ctx, uint32_t overlapped) {
    // (user, title, text, buttonCount, buttons*, activeButton, flags, result*, overlapped)
    const auto text = loadWideString(ctx.r5.u32);
    std::string narrow(text.begin(), text.end());
    // The default button, except for offers to sign in to Xbox LIVE: there is no LIVE, so
    // they get the last button (No/Cancel) instead of a sign-in the title then waits for.
    uint32_t button = ctx.r8.u32;
    std::string lowered = narrow;
    for (char& c : lowered) c = char(tolower((unsigned char)c));
    if (ctx.r6.u32 > 1 && (lowered.find("live") != std::string::npos || lowered.find("sign in") != std::string::npos))
        button = ctx.r6.u32 - 1;
    logf("[xam] message box answered with button %u of %u: %s", button, ctx.r6.u32, narrow.c_str());
    store32(ctx.r10.u32, button);
    notifySystemUi();
    ctx.r3.u64 = complete(overlapped, kErrorSuccess);
}
}  // namespace

LC_IMPORT(XamShowMessageBoxUI) { answerMessageBox(ctx, stackArgument(ctx, 8)); }
LC_IMPORT(XamShowMessageBoxUIEx) { answerMessageBox(ctx, stackArgument(ctx, 8)); }

LC_IMPORT(XamShowKeyboardUI) {
    // (user, flags, defaultText, title, description, buffer, length, overlapped)
    const auto text = loadWideString(ctx.r5.u32);
    writeWide(ctx.r8.u32, text, (std::max)(ctx.r9.u32, 1u));
    notifySystemUi();
    ctx.r3.u64 = complete(ctx.r10.u32, kErrorSuccess);
}

LC_IMPORT(XamShowDirtyDiscErrorUI) { fatal("The game reported a disc read error (missing or damaged data files)"); }

// ---- Notifications ---------------------------------------------------------------------

LC_IMPORT(XamNotifyCreateListener) {
    // (areas u64) -> handle
    auto listener = std::make_shared<ListenerObject>();
    listener->areas = ctx.r3.u64;
    listener->dispatcher = createDispatcherObject(kNotificationEvent, 16, 0);
    // System area: the local profile is already signed in.
    if (listener->areas & 1) postNotification(*listener, 0x0000000A, 1);  // XN_SYS_SIGNINCHANGED
    {
        std::lock_guard lock(listenerMutex);
        listeners.push_back(listener);
    }
    ctx.r3.u64 = createHandle(listener);
}

LC_IMPORT(XNotifyGetNext) {
    // (handle, matchId, id*, parameter*)
    auto listener = lookupHandleAs<ListenerObject>(ctx.r3.u32);
    if (!listener) { ctx.r3.u64 = 0; return; }
    std::lock_guard lock(listener->mutex);
    const uint32_t match = ctx.r4.u32;
    for (auto it = listener->queue.begin(); it != listener->queue.end(); ++it) {
        if (match && it->first != match) continue;
        store32(ctx.r5.u32, it->first);
        if (ctx.r6.u32) store32(ctx.r6.u32, it->second);
        listener->queue.erase(it);
        if (listener->queue.empty()) resetEvent(listener->dispatcher);
        LC_TRACE("xam", "[xam] XNotifyGetNext delivers %08X (%08X)", load32(ctx.r5.u32), ctx.r6.u32 ? load32(ctx.r6.u32) : 0);
        ctx.r3.u64 = 1;
        return;
    }
    ctx.r3.u64 = 0;
}

// ---- Input -------------------------------------------------------------------------------
// XINPUT_STATE { packet; buttons u16; triggers u8 x2; thumbs s16 x4 }

namespace {
// LOLLIPOP_INPUT_SCRIPT="ms:buttons,..." drives controller 0 for automated runs.
// Buttons are '+'-separated names; '-' releases everything.
struct ScriptedInput {
    std::vector<std::pair<uint32_t, uint16_t>> steps;
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    bool active = false;
};

uint16_t buttonMask(const std::string& name) {
    static const std::pair<const char*, uint16_t> buttons[] = {
        {"up", 0x0001}, {"down", 0x0002}, {"left", 0x0004}, {"right", 0x0008}, {"start", 0x0010},
        {"back", 0x0020}, {"ls", 0x0040}, {"rs", 0x0080}, {"lb", 0x0100}, {"rb", 0x0200},
        {"a", 0x1000}, {"b", 0x2000}, {"x", 0x4000}, {"y", 0x8000}};
    for (const auto& [label, mask] : buttons)
        if (name == label) return mask;
    return 0;
}

ScriptedInput& scriptedInput() {
    static ScriptedInput script = [] {
        ScriptedInput result;
        char text[4096]{};
        if (!GetEnvironmentVariableA("LOLLIPOP_INPUT_SCRIPT", text, sizeof(text))) return result;
        std::string spec = text;
        size_t position = 0;
        while (position < spec.size()) {
            size_t end = spec.find(',', position);
            if (end == std::string::npos) end = spec.size();
            const std::string step = spec.substr(position, end - position);
            const size_t colon = step.find(':');
            if (colon != std::string::npos) {
                uint16_t mask = 0;
                std::string names = step.substr(colon + 1);
                size_t at = 0;
                while (at <= names.size()) {
                    size_t plus = names.find('+', at);
                    if (plus == std::string::npos) plus = names.size();
                    mask |= buttonMask(names.substr(at, plus - at));
                    at = plus + 1;
                }
                result.steps.emplace_back(uint32_t(std::stoul(step.substr(0, colon))), mask);
            }
            position = end + 1;
        }
        result.active = !result.steps.empty();
        return result;
    }();
    return script;
}

uint16_t scriptedButtons() {
    auto& script = scriptedInput();
    const auto elapsed = uint32_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                                      std::chrono::steady_clock::now() - script.start).count());
    uint16_t buttons = 0;
    for (const auto& [time, mask] : script.steps)
        if (time <= elapsed) buttons = mask;
    return buttons;
}
}  // namespace

LC_IMPORT(XamInputGetState) {
    // (user, flags, state*)
    XINPUT_STATE state{};
    LC_TRACE("input", "[input] XamInputGetState user %u flags %X lr %08X", ctx.r3.u32, ctx.r4.u32, uint32_t(ctx.lr));
    // Controller 1 comes from the control file or input script when one is
    // active, else the XInput pad; keyboard and mouse join it once used.
    bool connected = false;
    bool synthesized = false;
    // LOLLIPOP_CONTROL_USER: which controller the control file drives (default 0).
    static const uint32_t controlUser = [] {
        char value[8]{};
        return GetEnvironmentVariableA("LOLLIPOP_CONTROL_USER", value, sizeof(value)) ? uint32_t(atoi(value)) : 0u;
    }();
    if (ctx.r3.u32 == controlUser && control::overridesPad()) {
        const auto pad = control::pad();
        state.Gamepad.wButtons = pad.buttons;
        state.Gamepad.bLeftTrigger = pad.leftTrigger;
        state.Gamepad.bRightTrigger = pad.rightTrigger;
        state.Gamepad.sThumbLX = pad.thumbs[0];
        state.Gamepad.sThumbLY = pad.thumbs[1];
        state.Gamepad.sThumbRX = pad.thumbs[2];
        state.Gamepad.sThumbRY = pad.thumbs[3];
        connected = synthesized = true;
    } else if (ctx.r3.u32 == 0 && scriptedInput().active) {
        state.Gamepad.wButtons = scriptedButtons();
        connected = synthesized = true;
    } else if (ctx.r3.u32 == 0) {
        // Every controller SDL knows (XInput, PlayStation, Switch, 8BitDo...) drives player 1,
        // the only signed-in profile: a pad reported as player 2 cannot load or save, and the
        // title then plays from player 1's input. Players 2-4 are never connected.
        host::VirtualPad pad;
        for (uint32_t index = 0; index < 4; ++index) {
            host::VirtualPad other;
            if (!host::gamepadState(index, other)) continue;
            host::mergePad(pad, other);
            connected = true;
        }
        if (connected && host::settings().stickDeadzone > 0) {
            // stick_deadzone: a radial deadzone, rescaled so full deflection stays full.
            const float zone = (std::min)(host::settings().stickDeadzone, 30) / 100.0f;
            for (int stick = 0; stick < 2; ++stick) {
                const float x = pad.thumbs[stick * 2] / 32767.0f, y = pad.thumbs[stick * 2 + 1] / 32767.0f;
                const float length = std::sqrt(x * x + y * y);
                const float scale = length <= zone ? 0.0f : (std::min)(1.0f, (length - zone) / (1.0f - zone)) / length;
                pad.thumbs[stick * 2] = int16_t(std::clamp(x * scale, -1.0f, 1.0f) * 32767.0f);
                pad.thumbs[stick * 2 + 1] = int16_t(std::clamp(y * scale, -1.0f, 1.0f) * 32767.0f);
            }
        }
        if (connected) {
            state.Gamepad.wButtons = pad.buttons;
            state.Gamepad.bLeftTrigger = pad.leftTrigger;
            state.Gamepad.bRightTrigger = pad.rightTrigger;
            state.Gamepad.sThumbLX = pad.thumbs[0];
            state.Gamepad.sThumbLY = pad.thumbs[1];
            state.Gamepad.sThumbRX = pad.thumbs[2];
            state.Gamepad.sThumbRY = pad.thumbs[3];
            synthesized = true;
        }
    }
    if (ctx.r3.u32 == 0 && host::keyboardMouseActive()) {
        host::VirtualPad merged{state.Gamepad.wButtons, state.Gamepad.bLeftTrigger, state.Gamepad.bRightTrigger,
                                {state.Gamepad.sThumbLX, state.Gamepad.sThumbLY, state.Gamepad.sThumbRX,
                                 state.Gamepad.sThumbRY}};
        host::mergePad(merged, host::keyboardMouseState());
        state.Gamepad.wButtons = merged.buttons;
        state.Gamepad.bLeftTrigger = merged.leftTrigger;
        state.Gamepad.bRightTrigger = merged.rightTrigger;
        state.Gamepad.sThumbLX = merged.thumbs[0];
        state.Gamepad.sThumbLY = merged.thumbs[1];
        state.Gamepad.sThumbRX = merged.thumbs[2];
        state.Gamepad.sThumbRY = merged.thumbs[3];
        connected = synthesized = true;
    }
    if (!connected) {
        ctx.r3.u64 = kErrorDeviceNotConnected;
        return;
    }
    // The F1 menu owns the controls while open (and until its buttons are released).
    if (ctx.r3.u32 == 0 && host::overlay::filterGamePad(state.Gamepad.wButtons)) {
        state.Gamepad = {};
        synthesized = true;
    }
    if (traceEnabled("inputstate") && (state.Gamepad.wButtons || state.Gamepad.sThumbLX || state.Gamepad.sThumbLY))
        logf("[input] user %u flags %X lr %08X buttons %04X lx %d ly %d packet %u", ctx.r3.u32, ctx.r4.u32,
             uint32_t(ctx.lr), state.Gamepad.wButtons, state.Gamepad.sThumbLX, state.Gamepad.sThumbLY, state.dwPacketNumber);
    if (synthesized) {
        // A changing packet number tells the title the state may differ.
        static std::atomic<uint32_t> packet{0};
        state.dwPacketNumber = ++packet;
    }
    const uint32_t out = ctx.r5.u32;
    store32(out + 0, state.dwPacketNumber);
    store16(out + 4, state.Gamepad.wButtons);
    *memory->host(out + 6) = state.Gamepad.bLeftTrigger;
    *memory->host(out + 7) = state.Gamepad.bRightTrigger;
    store16(out + 8, uint16_t(state.Gamepad.sThumbLX));
    store16(out + 10, uint16_t(state.Gamepad.sThumbLY));
    store16(out + 12, uint16_t(state.Gamepad.sThumbRX));
    store16(out + 14, uint16_t(state.Gamepad.sThumbRY));
    ctx.r3.u64 = kErrorSuccess;
}

LC_IMPORT(XamInputSetState) {
    // (user, flags, vibration*) where vibration = { left u16, right u16 }
    // Player 1's vibration goes to every connected controller.
    bool any = false;
    LC_TRACE("rumble", "[rumble] user %u left %u right %u (lr %08X)", ctx.r3.u32, load16(ctx.r5.u32),
             load16(ctx.r5.u32 + 2), uint32_t(ctx.lr));
    if (ctx.r3.u32 == 0)
        for (uint32_t index = 0; index < 4; ++index)
            any |= host::gamepadRumble(index, load16(ctx.r5.u32), load16(ctx.r5.u32 + 2));
    ctx.r3.u64 = any ? kErrorSuccess : kErrorDeviceNotConnected;
}

// ---- Title and system ---------------------------------------------------------------------

LC_IMPORT(XamGetExecutionId) {
    // (info**): pointer to the XEX execution id header field
    const uint32_t header = xexHeaderAddress();
    const uint32_t count = load32(header + 20);
    for (uint32_t i = 0; i < count; ++i) {
        if (load32(header + 24 + i * 8) != 0x40006) continue;
        store32(ctx.r3.u32, header + load32(header + 28 + i * 8));
        ctx.r3.u64 = kStatusSuccess;
        return;
    }
    ctx.r3.u64 = kStatusNotSupported;
}

LC_IMPORT(XamGetSystemVersion) { ctx.r3.u64 = 0x20044B00; }
LC_IMPORT(XamEnableInactivityProcessing) { ctx.r3.u64 = kErrorSuccess; }
LC_IMPORT(XamResetInactivity) { ctx.r3.u64 = kErrorSuccess; }
LC_IMPORT(XamLoaderLaunchTitle) {
    logf("[xam] XamLoaderLaunchTitle(%s): exiting", loadString(ctx.r3.u32).c_str());
    ExitProcess(0);
}
LC_IMPORT(XamLoaderTerminateTitle) {
    logf("[xam] XamLoaderTerminateTitle: exiting");
    ExitProcess(0);
}

LC_IMPORT(XGetAVPack) { ctx.r3.u64 = 6; }        // HDMI
LC_IMPORT(XGetGameRegion) { ctx.r3.u64 = 0xFF; }  // North America
LC_IMPORT(XGetLanguage) { ctx.r3.u64 = 1; }       // English

LC_IMPORT(ExGetXConfigSetting) {
    // (category, setting, buffer, bufferSize, requiredSize*)
    const uint16_t category = uint16_t(ctx.r3.u32), setting = uint16_t(ctx.r4.u32);
    const uint32_t buffer = ctx.r5.u32, bufferSize = ctx.r6.u32, requiredPtr = ctx.r7.u32;
    uint32_t value = 0, size = 4;
    if (category == 3 && setting == 0x9) value = 1;                 // user language: English
    else if (category == 3 && setting == 0xA) value = 0x00040000;   // video flags: widescreen
    else if (category == 3 && setting == 0x10) value = 0x67;        // country: United States
    else if (category == 2 && setting == 0x2) value = 0x00001000;   // AV region: NTSC-M
    else LC_TRACE("xam", "[xam] ExGetXConfigSetting %u/%u defaulted to zero", category, setting);
    if (requiredPtr) store16(requiredPtr, uint16_t(size));
    if (buffer) {
        if (bufferSize < size) { ctx.r3.u64 = kStatusBufferTooSmall; return; }
        store32(buffer, value);
    }
    ctx.r3.u64 = kStatusSuccess;
}

// ---- Sessions, voice and XMsg: online features are unavailable ---------------------------

namespace {
struct SessionObject : KernelObject {
    SessionObject() : KernelObject(Kind::Other) {}
};
}  // namespace

LC_IMPORT(XamSessionCreateHandle) {
    auto session = std::make_shared<SessionObject>();
    session->dispatcher = createDispatcherObject(kNotificationEvent, 16, 0);
    store32(ctx.r3.u32, createHandle(session));
    ctx.r3.u64 = kErrorSuccess;
}

LC_IMPORT(XamSessionRefObjByHandle) {
    auto session = lookupHandle(ctx.r3.u32);
    if (!session) { ctx.r3.u64 = kErrorInvalidParameter; return; }
    store32(ctx.r4.u32, session->dispatcher);
    ctx.r3.u64 = kErrorSuccess;
}

LC_IMPORT(XamVoiceCreate) { ctx.r3.u64 = kErrorDeviceNotConnected; }
LC_IMPORT(XamVoiceClose) { ctx.r3.u64 = kErrorSuccess; }
LC_IMPORT(XamVoiceHeadsetPresent) { ctx.r3.u64 = 0; }
LC_IMPORT(XamVoiceSubmitPacket) { ctx.r3.u64 = kErrorDeviceNotConnected; }

LC_IMPORT(XMsgStartIORequest) {
    // (app, message, overlapped, buffer, size)
    LC_TRACE("xam", "[xam] XMsgStartIORequest app %08X message %08X", ctx.r3.u32, ctx.r4.u32);
    ctx.r3.u64 = complete(ctx.r5.u32, kErrorFunctionFailed);
}

LC_IMPORT(XMsgStartIORequestEx) {
    LC_TRACE("xam", "[xam] XMsgStartIORequestEx app %08X message %08X", ctx.r3.u32, ctx.r4.u32);
    ctx.r3.u64 = complete(ctx.r5.u32, kErrorFunctionFailed);
}

LC_IMPORT(XMsgInProcessCall) {
    // (app, message, parameters, size). No system app answers offline. The result is an
    // HRESULT: titles test it for a negative value (Lollipop Chainsaw took the old
    // ERROR_FUNCTION_FAILED for success and allocated an unset size).
    LC_TRACE("xam", "[xam] XMsgInProcessCall app %08X message %08X", ctx.r3.u32, ctx.r4.u32);
    ctx.r3.u64 = 0x80004005;  // E_FAIL
}

LC_IMPORT(XMsgCancelIORequest) { ctx.r3.u64 = kStatusSuccess; }

// ---- Imports added for Lollipop Chainsaw ----------------------------------------

PPC_FUNC(__imp__XamContentCreate);

LC_IMPORT(XamContentCreateEx) {
    // (user, rootName, contentData*, flags, disposition*, license*, cacheSize, contentSize,
    //  overlapped [stack]): XamContentCreate with size hints.
    ctx.r9.u64 = stackArgument(ctx, 8);
    __imp__XamContentCreate(ctx, base);
}

LC_IMPORT(XamContentDelete) {
    // (user, contentData*, overlapped)
    const uint32_t contentData = ctx.r4.u32;
    const auto folder = contentRoot(load32(contentData + 4)) / std::filesystem::u8path(contentFileName(contentData));
    std::error_code error;
    const bool removed = std::filesystem::remove_all(folder, error) > 0;
    LC_TRACE("xam", "[xam] XamContentDelete '%s' -> %d", contentFileName(contentData).c_str(), removed);
    ctx.r3.u64 = complete(ctx.r5.u32, removed ? kErrorSuccess : kErrorFileNotFound);
}

LC_IMPORT(XamContentGetLicenseMask) {
    // (mask*, overlapped): the full game is licensed.
    if (ctx.r3.u32) store32(ctx.r3.u32, 0xFFFFFFFF);
    ctx.r3.u64 = complete(ctx.r4.u32, kErrorSuccess);
}

LC_IMPORT(XamCreateEnumeratorHandle) { ctx.r3.u64 = kErrorFunctionFailed; }
LC_IMPORT(XamGetPrivateEnumStructureFromHandle) { ctx.r3.u64 = kErrorInvalidParameter; }

LC_IMPORT(XamUserCreateAchievementEnumerator) {
    // (titleId, user, xuid, flags, offset, count, bufferSize*, handle*): no achievements.
    auto enumerator = std::make_shared<EnumeratorObject>();
    enumerator->itemSize = 0x24;
    if (ctx.r9.u32) store32(ctx.r9.u32, ctx.r8.u32 * enumerator->itemSize);
    store32(ctx.r10.u32, createHandle(enumerator));
    ctx.r3.u64 = kErrorSuccess;
}

LC_IMPORT(XamUserGetSigninInfo) {
    // (user, flags, XUSER_SIGNIN_INFO*): {xuid, flags, state, guest number, sponsor, name[16]}
    if (ctx.r3.u32 != 0) { ctx.r3.u64 = kErrorNoSuchUser; return; }
    const uint32_t info = ctx.r5.u32;
    std::memset(memory->host(info), 0, 0x28);
    store64(info + 0, kXuid);
    store32(info + 12, 1);  // signed in locally
    std::memcpy(memory->host(info + 0x18), "Player", 7);
    ctx.r3.u64 = kErrorSuccess;
}

LC_IMPORT(XamUserGetDeviceContext) {
    // (user, unknown, context*)
    if (ctx.r5.u32) store32(ctx.r5.u32, 0);
    ctx.r3.u64 = ctx.r3.u32 == 0 ? kErrorSuccess : kErrorNoSuchUser;
}

LC_IMPORT(XamInputGetCapabilities) {
    // (user, flags, XINPUT_CAPABILITIES*): {type, subtype, flags, gamepad (12), vibration (4)}
    if (ctx.r3.u32 != 0) { ctx.r3.u64 = kErrorDeviceNotConnected; return; }
    const uint32_t caps = ctx.r5.u32;
    std::memset(memory->host(caps), 0, 20);
    *memory->host(caps + 0) = 1;      // XINPUT_DEVTYPE_GAMEPAD
    *memory->host(caps + 1) = 1;      // XINPUT_DEVSUBTYPE_GAMEPAD
    store16(caps + 4, 0xF3FF);        // buttons
    *memory->host(caps + 6) = 0xFF;   // triggers
    *memory->host(caps + 7) = 0xFF;
    for (int i = 0; i < 4; ++i) store16(caps + 8 + i * 2, 0xFFC0);
    store16(caps + 16, 0xFFFF);       // vibration motors
    store16(caps + 18, 0xFFFF);
    ctx.r3.u64 = kErrorSuccess;
}

LC_IMPORT(XamLoaderGetLaunchDataSize) {
    if (ctx.r3.u32) store32(ctx.r3.u32, 0);
    ctx.r3.u64 = kErrorNotFound;
}
LC_IMPORT(XamLoaderGetLaunchData) { ctx.r3.u64 = kErrorNotFound; }

LC_IMPORT(XamReadTileToTexture) { ctx.r3.u64 = kErrorFunctionFailed; }
LC_IMPORT(XamWriteGamerTile) { ctx.r3.u64 = kErrorFunctionFailed; }
LC_IMPORT(XamVoiceIsActiveProcess) { ctx.r3.u64 = 0; }
LC_IMPORT(XNotifyPositionUI) {}
LC_IMPORT(XNetLogonGetTitleID) {
    // Execution info (0x40006): title id at +12.
    const uint32_t header = xexHeaderAddress(), count = load32(header + 20);
    ctx.r3.u64 = 0;
    for (uint32_t i = 0; i < count; ++i)
        if (load32(header + 24 + i * 8) == 0x40006) ctx.r3.u64 = load32(header + load32(header + 28 + i * 8) + 12);
}

// Online and social guide screens do not exist offline: they fail at once.
#define LC_GUIDE_UNAVAILABLE(name)                                                                \
    LC_IMPORT(name) {                                                                             \
        LC_TRACE("xam", "[xam] " #name " (unavailable)");                                         \
        ctx.r3.u64 = kErrorFunctionFailed;                                                        \
    }
LC_GUIDE_UNAVAILABLE(XamShowAchievementsUI)
LC_GUIDE_UNAVAILABLE(XamShowCustomPlayerListUI)
LC_GUIDE_UNAVAILABLE(XamShowFriendRequestUI)
LC_GUIDE_UNAVAILABLE(XamShowFriendsUI)
LC_GUIDE_UNAVAILABLE(XamShowGameInviteUI)
LC_GUIDE_UNAVAILABLE(XamShowMarketplaceUI)
LC_GUIDE_UNAVAILABLE(XamShowMessageComposeUI)
LC_GUIDE_UNAVAILABLE(XamShowMessagesUI)
LC_GUIDE_UNAVAILABLE(XamShowPlayerReviewUI)
LC_GUIDE_UNAVAILABLE(XamShowPlayersUI)
LC_GUIDE_UNAVAILABLE(XamShowQuickChatUI)

// XamTaskSchedule(callback, message, flags, handle*): runs callback(message) on a new thread.
LC_IMPORT(XamTaskSchedule) {
    uint32_t threadId = 0;
    const uint32_t handle = createThread(0x10000, ctx.r3.u32, ctx.r4.u32, 0, false, threadId);
    LC_TRACE("xam", "[xam] XamTaskSchedule %08X(%08X) -> %08X", ctx.r3.u32, ctx.r4.u32, handle);
    if (ctx.r6.u32) store32(ctx.r6.u32, handle);
    ctx.r3.u64 = handle ? kStatusSuccess : kStatusNoMemory;
}
LC_IMPORT(XamTaskCloseHandle) { ctx.r3.u64 = closeHandle(ctx.r3.u32) ? kStatusSuccess : kStatusInvalidHandle; }
LC_IMPORT(XamTaskShouldExit) { ctx.r3.u64 = 0; }
