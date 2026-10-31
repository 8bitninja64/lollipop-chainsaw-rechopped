#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace lc::gpu {
// An entry owns its stamp. Re-arming a shared page for another entry must not
// make this entry's pre-write contents valid again.
class PageStamp {
public:
    template<class Version> bool matches(uint32_t first, uint32_t last, Version version) const {
        if (last < first || first != first_ || versions_.size() != uint64_t(last) - first + 1) return false;
        for (std::size_t i = 0; i < versions_.size(); ++i)
            if (versions_[i] != version(first + uint32_t(i))) return false;
        return true;
    }
    template<class Version> void capture(uint32_t first, uint32_t last, Version version) {
        first_ = first;
        versions_.resize(last >= first ? uint64_t(last) - first + 1 : 0);
        for (std::size_t i = 0; i < versions_.size(); ++i) versions_[i] = version(first + uint32_t(i));
    }
private:
    uint32_t first_ = 0;
    std::vector<uint64_t> versions_;
};
} // namespace lc::gpu
