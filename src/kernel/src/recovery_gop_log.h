#pragma once

#include <stdint.h>

namespace brook {

// A busy ring or framebuffer must not lose the previous frame or block boot.
class RecoveryGopLog {
public:
    template<typename Snapshot, typename Draw>
    bool Update(Snapshot snapshot, Draw draw) {
        const int count = snapshot(next_, sizeof(next_));
        if (count < 0 || static_cast<unsigned>(count) > sizeof(next_)) return false;
        if (count == visibleCount_) {
            int i = 0;
            while (i < count && next_[i] == visible_[i]) ++i;
            if (i == count) return true;
        }
        if (!draw(next_, static_cast<uint32_t>(count))) return false;
        for (int i = 0; i < count; ++i) visible_[i] = next_[i];
        visibleCount_ = count;
        return true;
    }

private:
    char next_[2048]{};
    char visible_[2048]{};
    int visibleCount_ = -1;
};

} // namespace brook
