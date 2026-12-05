#include "../../kernel/src/recovery_gop_log.h"
#include "../../kernel/src/tty_framebuffer_gate.h"

#include <cassert>
#include <cstring>
#include <string_view>

int main() {
    brook::RecoveryGopLog log;
    brook::TtyFramebufferGate framebuffer;
    framebuffer.MakeManaged();
    bool ringBusy = false;
    std::string_view next = "initial\n";
    std::string_view displayed;
    unsigned writes = 0;
    auto snapshot = [&](char* out, uint32_t capacity) {
        if (ringBusy) return -16;
        assert(next.size() <= capacity);
        std::memcpy(out, next.data(), next.size());
        return static_cast<int>(next.size());
    };
    auto draw = [&](const char* text, uint32_t count) {
        using Access = brook::TtyFramebufferGate::Access;
        if (!framebuffer.TryEnter(Access::Draw)) return false;
        assert(std::string_view(text, count) == next);
        displayed = next;
        ++writes;
        framebuffer.Leave(Access::Draw);
        return true;
    };
    assert(log.Update(snapshot, draw) && displayed == "initial\n" && writes == 1);
    next = "checker is still waiting\n";
    ringBusy = true;
    assert(!log.Update(snapshot, draw) && writes == 1);
    ringBusy = false;
    assert(framebuffer.TryEnter(brook::TtyFramebufferGate::Access::Draw));
    assert(!log.Update(snapshot, draw) && writes == 1);
    framebuffer.Leave(brook::TtyFramebufferGate::Access::Draw);
    assert(log.Update(snapshot, draw) && displayed == next && writes == 2);
    assert(log.Update(snapshot, draw) && writes == 2);
    next = "checker still running\n";
    assert(framebuffer.TryClose());
    assert(!log.Update(snapshot, draw) && writes == 2);
    framebuffer.Open();
    assert(log.Update(snapshot, draw) && displayed == next && writes == 3);
}
