#pragma once

#include "launcher_model.h"

namespace brook {

struct TaskbarItemIdentity {
    enum class Kind : uint8_t { None, Pin, Window };
    Kind kind = Kind::None;
    uint64_t window = 0;
    char pin[LauncherLimits::KeyLength]{};

    static TaskbarItemIdentity Pin(const char* key)
    {
        TaskbarItemIdentity id;
        if (!key || !key[0]) return id;
        id.kind = Kind::Pin;
        unsigned i = 0;
        for (; i + 1 < sizeof(id.pin) && key[i]; ++i) id.pin[i] = key[i];
        return key[i] ? TaskbarItemIdentity{} : id;
    }
    static TaskbarItemIdentity Window(uint64_t incarnation)
    {
        TaskbarItemIdentity id;
        if (incarnation) {
            id.kind = Kind::Window;
            id.window = incarnation;
        }
        return id;
    }
    bool operator==(const TaskbarItemIdentity& other) const
    {
        if (kind != other.kind || window != other.window) return false;
        for (unsigned i = 0; i < sizeof(pin); ++i)
            if (pin[i] != other.pin[i]) return false;
        return true;
    }
    explicit operator bool() const { return kind != Kind::None; }
};

struct TaskbarPage {
    uint32_t output, width, height;
    int selected;
    TaskbarItemIdentity first;
    bool operator==(const TaskbarPage& other) const
    {
        return output == other.output && width == other.width && height == other.height &&
               selected == other.selected && first == other.first;
    }
};

// Own one primary press through release. A cancelled drag must not turn back
// into a click, even if the pointer returns to the starting button.
class TaskbarGesture {
public:
    enum class Action : uint8_t { None, Activate, Move };
    struct Result {
        Action action = Action::None;
        TaskbarItemIdentity source{};
    };
    bool Press(TaskbarItemIdentity source, TaskbarPage page, int32_t x, int32_t y)
    {
        if (!source || Held()) return false;
        source_ = source;
        page_ = page;
        x_ = x;
        y_ = y;
        return true;
    }
    bool Held() const { return bool(source_); }
    void Cancel() { if (Held()) cancelled_ = true; }
    void Motion(TaskbarPage page, int32_t x, int32_t y, uint32_t threshold)
    {
        if (!(page == page_)) Cancel();
        const int64_t dx = int64_t(x) - x_, dy = int64_t(y) - y_;
        if (dx >= threshold || dx <= -int64_t(threshold) || dy >= threshold || dy <= -int64_t(threshold))
            dragging_ = true;
    }
    Result Release(TaskbarItemIdentity target, TaskbarPage page, int32_t x, int32_t y, uint32_t threshold)
    {
        if (!Held()) return {};
        Motion(page, x, y, threshold);
        const auto source = source_;
        const auto action = cancelled_ || !target ? Action::None :
            dragging_ ? (source == target ? Action::None : Action::Move) :
                        (source == target ? Action::Activate : Action::None);
        *this = {};
        return {action, source};
    }

private:
    TaskbarItemIdentity source_{};
    TaskbarPage page_{};
    int32_t x_ = 0, y_ = 0;
    bool dragging_ = false, cancelled_ = false;
};

// The rendered and hit-tested list shares one mixed order. New entries are
// appended in their normal order. Pin persistence is managed separately.
template<unsigned Capacity> class TaskbarOrder {
public:
    template<class Entry> void Apply(Entry* entries, unsigned count) const
    {
        if (!count_ || count > Capacity) return;
        unsigned ranks[Capacity];
        for (unsigned i = 0; i < count; ++i) {
            const auto entry = entries[i];
            unsigned rank = 0;
            while (rank < count_ && !(keys_[rank] == entry.id)) ++rank;
            unsigned at = i;
            while (at && ranks[at - 1] > rank) {
                ranks[at] = ranks[at - 1];
                entries[at] = entries[at - 1];
                --at;
            }
            ranks[at] = rank;
            entries[at] = entry;
        }
    }

    template<class Entry> bool Move(Entry* entries, unsigned count, TaskbarItemIdentity source,
                                    TaskbarItemIdentity target)
    {
        if (!source || !target || source == target || count > Capacity) return false;
        unsigned from = count, to = count;
        for (unsigned i = 0; i < count; ++i) {
            if (entries[i].id == source) from = i;
            if (entries[i].id == target) to = i;
        }
        if (from == count || to == count) return false;
        const auto moved = entries[from];
        if (from < to) {
            for (unsigned i = from; i < to; ++i) entries[i] = entries[i + 1];
        } else {
            for (unsigned i = from; i > to; --i) entries[i] = entries[i - 1];
        }
        entries[to] = moved;
        count_ = count;
        for (unsigned i = 0; i < count; ++i) keys_[i] = entries[i].id;
        return true;
    }

private:
    TaskbarItemIdentity keys_[Capacity]{};
    unsigned count_ = 0;
};

} // namespace brook
