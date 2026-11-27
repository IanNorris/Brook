#pragma once
#include <stdint.h>

namespace brook {

inline constexpr uint32_t AgentTextLimit = 48;
inline constexpr uint64_t AgentLeaseMs = 600000;
inline constexpr uint64_t AgentFinishMs = 5000;
inline constexpr char AgentStatusPrefix[] = "bridge hardware agent-status ";

enum class AgentOp { Begin, Step, Next, Progress, Prompt, Finish, Clear, Status };
enum class AgentResult { None, Waiting, Done, Skipped, Cancelled };
enum class AgentOutcome { Done, Failed, Skipped };
enum class AgentExtra { None, Skip, Cancel };

struct AgentStatusCommand {
    AgentOp op{};
    char id[33]{};
    char text[AgentTextLimit + 1]{};
    uint32_t number{};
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
    char op[9]{};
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
    else return false;
    if (out.op == AgentOp::Clear || out.op == AgentOp::Status) return !*p;
    if (*p++ != ' ') return false;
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
    uint64_t revision{}, promptId{};
    uint32_t elapsed{}, expected{}, previousSeconds{};
    int percent{-1};
    AgentOutcome outcome{};
    AgentExtra extra{};
    AgentResult result{};
    bool active{}, visible{};
};

struct AgentStatusModel {
    AgentStatusView view{};
    uint64_t expires{}, started{}, lastMutation{}, promptSerial{};
    bool mutated{};

    void Expire(uint64_t now) {
        if (!view.visible || now < expires) return;
        view.visible = view.active = false;
        if (view.result == AgentResult::Waiting) view.result = AgentResult::Cancelled;
        ++view.revision;
    }

    AgentStatusView Read(uint64_t now) {
        Expire(now);
        auto copy = view;
        if (copy.active && *copy.current) copy.elapsed = uint32_t((now - started) / 1000);
        return copy;
    }

    int Run(const AgentStatusCommand& c, uint64_t now) {
        Expire(now);
        const bool owns = AgentEqual(c.id, view.id);
        if (c.op == AgentOp::Status) return owns ? 0 : -2;
        if (c.op == AgentOp::Begin) {
            if (view.active) return owns ? 0 : -16;
            if (owns) return -17;
        } else if (!owns || !view.active) {
            if (owns && (c.op == AgentOp::Clear || c.op == AgentOp::Finish)) return 0;
            return -2;
        }
        if (mutated && now - lastMutation < 100) return -11;
        if (c.op == AgentOp::Prompt && view.result == AgentResult::Waiting) return -16;
        lastMutation = now;
        mutated = true;
        const uint64_t revision = view.revision + 1;
        expires = now + AgentLeaseMs;
        switch (c.op) {
        case AgentOp::Begin:
            view = {};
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
            view.active = false;
            if (view.result == AgentResult::Waiting) view.result = AgentResult::Cancelled;
            break;
        case AgentOp::Clear:
            view.active = view.visible = false;
            if (view.result == AgentResult::Waiting) view.result = AgentResult::Cancelled;
            break;
        case AgentOp::Status: break;
        }
        view.revision = revision;
        return 0;
    }

    bool Choose(uint64_t promptId, bool secondary, uint64_t now) {
        Expire(now);
        if (!view.active || view.result != AgentResult::Waiting || promptId != view.promptId) return false;
        if (secondary && view.extra == AgentExtra::None) return false;
        view.result = !secondary ? AgentResult::Done :
            view.extra == AgentExtra::Skip ? AgentResult::Skipped : AgentResult::Cancelled;
        ++view.revision;
        return true;
    }

private:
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
int AgentStatusApply(const AgentStatusCommand&, AgentStatusView*);
bool AgentStatusChoose(uint64_t promptId, bool secondary);

}
