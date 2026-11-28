#pragma once
#include <stdint.h>
#include "input.h"

namespace brook {

inline constexpr uint32_t AgentTextLimit = 48;
inline constexpr uint64_t AgentLeaseMs = 600000;
inline constexpr uint64_t AgentFinishMs = 5000;
inline constexpr char AgentStatusPrefix[] = "bridge hardware agent-status ";

enum class AgentOp { Begin, Step, Next, Progress, Prompt, Finish, Clear, Status, Say, Messages, Ack, Wait };
enum class AgentResult { None, Waiting, Done, Skipped, Cancelled };
enum class AgentOutcome { Done, Failed, Skipped };
enum class AgentExtra { None, Skip, Cancel };
enum class AgentButton { None, Done, Skip, Manual, GiveBack, Pause, Chat, Resume };
inline constexpr unsigned AgentMessageLimit = 8;
inline constexpr unsigned AgentChatRows = 4;
// Event bits are stable protocol values. Cursors survive status updates.
enum class AgentEvent : unsigned { Message, Pause, Resume, Done, Skip, IllDoIt, GiveBack, Count };
inline constexpr uint32_t AgentEventMask = (1u << unsigned(AgentEvent::Count)) - 1;
inline constexpr uint32_t AgentWaitMaxMs = 60000;
inline const char* AgentEventName(unsigned event) {
    constexpr const char* names[] = {"message", "pause", "resume", "done", "skip", "ill_do_it", "give_back"};
    return event < unsigned(AgentEvent::Count) ? names[event] : "unknown";
}
struct AgentMessage {
    uint32_t id{};
    uint64_t timeMs{};
    char text[AgentTextLimit + 1]{};
    bool local{};
};
struct AgentMessages {
    AgentMessage messages[AgentChatRows]{};
    unsigned count{};
    uint32_t oldest{}, latest{};
};

struct AgentStatusCommand {
    AgentOp op{};
    char id[33]{};
    char text[AgentTextLimit + 1]{};
    uint32_t number{}, eventMask{}, since{};
    AgentOutcome outcome{};
    AgentExtra extra{};
};

inline bool AgentEqual(const char* a, const char* b) {
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}

inline int AgentHex(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

inline bool AgentWord(const char*& p, char* word, unsigned capacity) {
    unsigned length = 0;
    while (*p && *p != ' ') {
        if (length + 1 >= capacity) return false;
        word[length++] = *p++;
    }
    word[length] = 0;
    return length != 0;
}

inline bool AgentNumber(const char*& p, uint32_t& value, uint32_t max) {
    if (*p < '0' || *p > '9') return false;
    value = 0;
    while (*p >= '0' && *p <= '9') {
        const uint32_t digit = *p++ - '0';
        if (digit > max || value > (max - digit) / 10) return false;
        value = value * 10 + digit;
    }
    return !*p || *p == ' ';
}

inline bool ParseAgentStatus(const char* p, AgentStatusCommand& out) {
    out = {};
    char op[10]{};
    if (!AgentWord(p, op, sizeof(op)) || *p++ != ' ' ||
        !AgentWord(p, out.id, sizeof(out.id))) return false;
    for (unsigned i = 0; i < 32; ++i) if (AgentHex(out.id[i]) < 0) return false;
    if (AgentEqual(op, "begin")) out.op = AgentOp::Begin;
    else if (AgentEqual(op, "step")) out.op = AgentOp::Step;
    else if (AgentEqual(op, "next")) out.op = AgentOp::Next;
    else if (AgentEqual(op, "progress")) out.op = AgentOp::Progress;
    else if (AgentEqual(op, "prompt")) out.op = AgentOp::Prompt;
    else if (AgentEqual(op, "finish")) out.op = AgentOp::Finish;
    else if (AgentEqual(op, "clear")) out.op = AgentOp::Clear;
    else if (AgentEqual(op, "status")) out.op = AgentOp::Status;
    else if (AgentEqual(op, "say")) out.op = AgentOp::Say;
    else if (AgentEqual(op, "messages")) out.op = AgentOp::Messages;
    else if (AgentEqual(op, "ack")) out.op = AgentOp::Ack;
    else if (AgentEqual(op, "wait")) out.op = AgentOp::Wait;
    else return false;
    if (out.op == AgentOp::Clear || out.op == AgentOp::Status) return !*p;
    if (*p++ != ' ') return false;
    if (out.op == AgentOp::Wait)
        return AgentNumber(p, out.number, AgentWaitMaxMs) && *p++ == ' ' &&
               AgentNumber(p, out.eventMask, AgentEventMask) && out.eventMask && *p++ == ' ' &&
               AgentNumber(p, out.since, ~uint32_t{0}) && !*p;
    if (out.op == AgentOp::Messages || out.op == AgentOp::Ack)
        return AgentNumber(p, out.number, ~uint32_t{0}) && !*p && (out.op != AgentOp::Ack || out.number);
    if (out.op == AgentOp::Progress) return AgentNumber(p, out.number, 100) && !*p;
    if (out.op == AgentOp::Step) {
        char outcome[8]{};
        if (!AgentNumber(p, out.number, 86400) || *p++ != ' ' ||
            !AgentWord(p, outcome, sizeof(outcome)) || *p++ != ' ') return false;
        if (AgentEqual(outcome, "ok")) out.outcome = AgentOutcome::Done;
        else if (AgentEqual(outcome, "failed")) out.outcome = AgentOutcome::Failed;
        else if (AgentEqual(outcome, "skipped")) out.outcome = AgentOutcome::Skipped;
        else return false;
    }
    if (out.op == AgentOp::Prompt) {
        char extra[7]{};
        if (!AgentWord(p, extra, sizeof(extra)) || *p++ != ' ') return false;
        if (AgentEqual(extra, "skip")) out.extra = AgentExtra::Skip;
        else if (AgentEqual(extra, "cancel")) out.extra = AgentExtra::Cancel;
        else if (!AgentEqual(extra, "none")) return false;
    }
    unsigned n = 0;
    while (*p) {
        if (n == AgentTextLimit || !p[1]) return false;
        const int high = AgentHex(p[0]), low = AgentHex(p[1]);
        if (high < 0 || low < 0) return false;
        const int byte = high * 16 + low;
        if (byte < 32 || byte > 126) return false;
        out.text[n++] = char(byte);
        p += 2;
    }
    return n || out.op == AgentOp::Next;
}

struct AgentStatusView {
    char id[33]{};
    char goal[AgentTextLimit + 1]{}, previous[AgentTextLimit + 1]{};
    char current[AgentTextLimit + 1]{}, next[AgentTextLimit + 1]{};
    char prompt[AgentTextLimit + 1]{}, finish[AgentTextLimit + 1]{};
    uint64_t revision{}, promptId{}, generation{};
    uint32_t elapsed{}, expected{}, previousSeconds{};
    int percent{-1};
    AgentOutcome outcome{};
    AgentExtra extra{};
    AgentResult result{};
    bool active{}, visible{}, manual{}, paused{}, acknowledged{}, chat{}, resumeRequested{};
    uint64_t stepId{};
    uint32_t latestMessage{}, pauseId{}, eventCursor{};
    char draft[AgentTextLimit + 1]{};
    AgentMessages scrollback{};
};

struct AgentStatusModel {
    AgentStatusView view{};
    uint64_t expires{}, started{}, lastMutation{}, promptSerial{}, pausedAt{}, generation{};
    bool mutated{};
    AgentMessage messages[AgentMessageLimit]{};
    uint32_t latest{}, chatOffset{};
    uint32_t eventSerial{}, eventLast[unsigned(AgentEvent::Count)]{};

    uint32_t EventsSince(uint32_t since, uint32_t mask) const {
        uint32_t found = 0;
        for (unsigned i = 0; i < unsigned(AgentEvent::Count); ++i)
            if ((mask & (1u << i)) && eventLast[i] > since) found |= 1u << i;
        return found;
    }

    void Expire(uint64_t now) {
        // A timeout must never silently transfer input back to the agent.
        if (!view.visible || view.paused || view.manual || now < expires) return;
        view.visible = view.active = view.chat = false;
        view.manual = false;
        if (view.result == AgentResult::Waiting) view.result = AgentResult::Cancelled;
        ++view.revision;
    }

    AgentMessages ReadMessages(uint32_t since) const {
        AgentMessages result{};
        result.latest = latest;
        if (!latest) return result;
        result.oldest = latest > AgentMessageLimit ? latest - AgentMessageLimit + 1 : 1;
        const auto count = latest < AgentMessageLimit ? latest : AgentMessageLimit;
        for (unsigned i = 0; i < count && result.count < AgentChatRows; ++i) {
            const auto id = result.oldest + i;
            if (id > since) result.messages[result.count++] = messages[(id - 1) % AgentMessageLimit];
        }
        return result;
    }

    AgentStatusView Read(uint64_t now) {
        Expire(now);
        auto copy = view;
        if (copy.active && *copy.current)
            copy.elapsed = uint32_t(((copy.paused ? pausedAt : now) - started) / 1000);
        if (copy.chat) {
            const auto last = latest - chatOffset;
            copy.scrollback = ReadMessages(last > AgentChatRows ? last - AgentChatRows : 0);
        }
        return copy;
    }

    int Run(const AgentStatusCommand& c, uint64_t now) {
        Expire(now);
        const bool owns = AgentEqual(c.id, view.id);
        if (c.op == AgentOp::Status || c.op == AgentOp::Messages || c.op == AgentOp::Wait) {
            if (!owns) return -2;
            return c.op == AgentOp::Wait && c.since > eventSerial ? -22 : 0;
        }
        if (c.op == AgentOp::Ack) {
            if (!owns || !view.paused || c.number != view.pauseId) return -2;
            if (!view.acknowledged) {
                view.acknowledged = true;
                if (view.resumeRequested) Resume(now);
                ++view.revision;
            }
            return 0;
        }
        if (c.op == AgentOp::Begin) {
            if (view.active) return owns ? 0 : -16;
        } else if (!owns || !view.active) {
            if (owns && (c.op == AgentOp::Clear || c.op == AgentOp::Finish)) return 0;
            return -2;
        }
        if (view.paused && c.op != AgentOp::Say && c.op != AgentOp::Next &&
            (c.op != AgentOp::Finish || !view.acknowledged)) return -16;
        if (view.manual && !view.paused && (c.op == AgentOp::Step || c.op == AgentOp::Progress ||
                            c.op == AgentOp::Clear || c.op == AgentOp::Finish ||
                            c.op == AgentOp::Prompt)) return -16;
        if (mutated && now - lastMutation < 100) return -11;
        if ((c.op == AgentOp::Prompt || c.op == AgentOp::Step) &&
            view.result == AgentResult::Waiting) return -16;
        lastMutation = now;
        mutated = true;
        const uint64_t revision = view.revision + 1;
        expires = now + AgentLeaseMs;
        switch (c.op) {
        case AgentOp::Begin:
            view = {};
            view.generation = ++generation;
            latest = chatOffset = 0;
            for (auto& last : eventLast) last = 0;
            view.eventCursor = eventSerial;
            Copy(view.id, c.id);
            Copy(view.goal, c.text);
            view.active = view.visible = true;
            break;
        case AgentOp::Step:
            Copy(view.previous, view.current);
            view.previousSeconds = *view.current ? uint32_t((now - started) / 1000) : 0;
            view.outcome = c.outcome;
            Copy(view.current, c.text);
            if (AgentEqual(view.current, view.next)) view.next[0] = 0;
            view.expected = c.number;
            view.percent = -1;
            started = now;
            ++view.stepId;
            break;
        case AgentOp::Next: Copy(view.next, c.text); break;
        case AgentOp::Progress: view.percent = int(c.number); break;
        case AgentOp::Prompt:
            Copy(view.prompt, c.text);
            view.extra = c.extra;
            view.result = AgentResult::Waiting;
            view.promptId = ++promptSerial;
            break;
        case AgentOp::Finish:
            Copy(view.finish, c.text);
            expires = now + AgentFinishMs;
            view.active = view.chat = view.paused = view.manual = view.resumeRequested = false;
            if (view.result == AgentResult::Waiting) view.result = AgentResult::Cancelled;
            break;
        case AgentOp::Clear:
            view.active = view.visible = view.chat = false;
            if (view.result == AgentResult::Waiting) view.result = AgentResult::Cancelled;
            break;
        case AgentOp::Say: AddMessage(c.text, false, now); break;
        case AgentOp::Status:
        case AgentOp::Messages:
        case AgentOp::Ack:
        case AgentOp::Wait: break;
        }
        view.revision = revision;
        return 0;
    }

    bool Choose(const AgentStatusView& painted, AgentButton button, uint64_t now) {
        Expire(now);
        if (!view.active || !AgentEqual(painted.id, view.id) || painted.generation != view.generation) return false;
        if (button == AgentButton::Chat) return ToggleChat(now);
        if (button == AgentButton::Pause) {
            if (view.paused || view.pauseId != painted.pauseId) return false;
            view.paused = view.chat = true;
            view.acknowledged = false;
            ++view.pauseId;
            if (!view.pauseId) ++view.pauseId;
            pausedAt = now;
            Event(AgentEvent::Pause);
            ++view.revision;
            return true;
        }
        if (button == AgentButton::Resume) {
            if (!view.paused || view.pauseId != painted.pauseId) return false;
            // The command that was in flight may only observe Pause later.
            // Remember a quick Resume, but keep suppression until its acknowledgement.
            if (view.acknowledged) Resume(now);
            else view.resumeRequested = true;
            ++view.revision;
            return true;
        }
        if (view.paused || view.stepId != painted.stepId) return false;
        if (button == AgentButton::Manual && *view.current && !view.manual) {
            view.manual = true;
            Event(AgentEvent::IllDoIt);
        } else if (button == AgentButton::GiveBack && view.manual) {
            view.manual = view.chat = false;
            Event(AgentEvent::GiveBack);
        } else if (button == AgentButton::Done && view.manual) {
            view.manual = view.chat = false;
            view.result = AgentResult::Done;
        } else {
            if (view.result != AgentResult::Waiting || painted.promptId != view.promptId) return false;
            if (button == AgentButton::Done) view.result = AgentResult::Done;
            else if (button == AgentButton::Skip && view.extra != AgentExtra::None)
                view.result = view.extra == AgentExtra::Skip ? AgentResult::Skipped : AgentResult::Cancelled;
            else return false;
        }
        if (button == AgentButton::Done) Event(AgentEvent::Done);
        if (button == AgentButton::Skip) Event(AgentEvent::Skip);
        expires = now + AgentLeaseMs;
        ++view.revision;
        return true;
    }

    bool ToggleChat(uint64_t now) {
        Expire(now);
        if (!view.active) return false;
        view.chat = !view.chat;
        ++view.revision;
        return true;
    }

    AgentMessage ChatKey(uint8_t scan, char ascii, uint8_t modifiers, uint64_t now) {
        Expire(now);
        if (!view.chat || !view.active) return {};
        unsigned n = 0;
        while (view.draft[n]) ++n;
        if (scan == 0x01) view.chat = false;
        else if (scan == 0x0e && n) view.draft[n - 1] = 0;
        else if (scan == 0x1c && n) {
            const auto message = AddMessage(view.draft, true, now);
            view.draft[0] = 0;
            ++view.revision;
            return message;
        } else if (scan == SC_EXT_PGUP || scan == SC_EXT_PGDN) {
            if (scan == SC_EXT_PGUP && chatOffset + AgentChatRows < latest && chatOffset < AgentMessageLimit - AgentChatRows)
                ++chatOffset;
            if (scan == SC_EXT_PGDN && chatOffset) --chatOffset;
        } else if (ascii >= 32 && ascii <= 126 && n < AgentTextLimit && !(modifiers & (INPUT_MOD_CTRL | INPUT_MOD_ALT))) {
            view.draft[n] = ascii;
            view.draft[n + 1] = 0;
        } else return {};
        ++view.revision;
        return {};
    }

private:
    void Event(AgentEvent event) {
        // Exhaustion is unreachable in a normal boot. Saturation avoids reuse.
        if (eventSerial != ~uint32_t{0}) ++eventSerial;
        eventLast[unsigned(event)] = view.eventCursor = eventSerial;
    }

    void Resume(uint64_t now) {
        Event(AgentEvent::Resume);
        if (*view.current) started += now - pausedAt;
        view.paused = view.resumeRequested = view.chat = false;
        expires = now + AgentLeaseMs;
    }

    AgentMessage AddMessage(const char* text, bool local, uint64_t now) {
        if (latest == ~uint32_t{0}) return {};
        auto& entry = messages[latest % AgentMessageLimit];
        entry = {};
        entry.id = ++latest;
        entry.timeMs = now;
        entry.local = local;
        Copy(entry.text, text);
        view.latestMessage = latest;
        if (local) Event(AgentEvent::Message);
        chatOffset = 0;
        return entry;
    }

    template <unsigned Size> static void Copy(char (&dest)[Size], const char* src) {
        unsigned i = 0;
        for (; i + 1 < Size && src[i]; ++i) dest[i] = src[i];
        dest[i] = 0;
    }
};

inline const char* AgentResultName(AgentResult result) {
    switch (result) {
    case AgentResult::None: return "none";
    case AgentResult::Waiting: return "waiting";
    case AgentResult::Done: return "done";
    case AgentResult::Skipped: return "skipped";
    case AgentResult::Cancelled: return "cancelled";
    }
    return "none";
}

AgentStatusView AgentStatusSnapshot();
int AgentStatusApply(const AgentStatusCommand&, AgentStatusView*, AgentMessages*);
int AgentStatusWait(const AgentStatusCommand&, AgentStatusView*, uint32_t* matched);
bool AgentStatusChoose(const AgentStatusView&, AgentButton);
bool AgentStatusToggleChat();
void AgentStatusChatKey(uint8_t scan, char ascii, uint8_t modifiers);
bool AgentStatusBlocksRemoteInput();
bool AgentStatusPaused();
bool AgentStatusChatFocused();
bool AgentStatusAvailable();

}
