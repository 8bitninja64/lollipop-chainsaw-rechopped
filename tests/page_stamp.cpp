#include "../runtime/gpu/page_stamp.h"
#include <array>
#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)
int main() {
    std::array<uint64_t, 4> versions{};
    auto read = [&](uint32_t page) { return versions.at(page); };
    lc::gpu::PageStamp a, b, separate;
    CHECK(!a.matches(0, 1, read));
    a.capture(0, 1, read);
    b.capture(1, 2, read);
    separate.capture(3, 3, read);
    CHECK(a.matches(0, 1, read) && b.matches(1, 2, read));
    ++versions[1]; // A guest write invalidates both overlapping cached entries.
    a.capture(0, 1, read); // Refresh/re-arm A; B must remain stale.
    CHECK(a.matches(0, 1, read));
    CHECK(!b.matches(1, 2, read));
    CHECK(separate.matches(3, 3, read));
    b.capture(1, 2, read);
    CHECK(b.matches(1, 2, read));
    ++versions[2]; // A write after capture also invalidates B.
    CHECK(!b.matches(1, 2, read));
    CHECK(a.matches(0, 1, read));
    CHECK(!a.matches(1, 2, read));
    CHECK(!a.matches(0, 0, read));
    return 0;
}
