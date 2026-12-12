#pragma once
#include "desktop_calendar.h"
#include "../../shared/update/feature_flag_boot.h"
#include <stdint.h>

namespace brook {

inline constexpr unsigned BuildIdCapacity = 96;
inline constexpr unsigned BuildCommitCapacity = 65;
inline constexpr unsigned BuildProvenanceLimit = 128;
inline constexpr unsigned BuildReleaseNotesLimit = 4096;

struct DesktopBuildNotes {
    char text[BuildReleaseNotesLimit + 1];
};

enum class BuildTimestampSource : uint8_t { Unknown, Clock, SourceDateEpoch };

struct DesktopBuildProvenance {
    char assemblyCommit[BuildCommitCapacity];
    char assembledUtc[21];
    BuildTimestampSource timestampSource;
    bool dirty;
};

struct DesktopBuildFeatureArchive {
    char text[4096];
    uint64_t index, slots;
    bool open, busy;
    bool Older() const { return !busy && slots && index < slots && index != 0; }
    bool Newer() const { return !busy && slots && index < slots - 1; }
};

struct DesktopBuildFeatures {
    static constexpr unsigned HeaderRows = 3;
    static constexpr unsigned ArchiveButtonRow = HeaderRows;
    static constexpr unsigned FirstSettingRow = ArchiveButtonRow + 1;
    static constexpr unsigned ArchiveBackRow = 1;
    static constexpr unsigned ArchiveOlderRow = 2;
    static constexpr unsigned ArchiveNewerRow = 3;
    static constexpr unsigned ValueSize = 257;
    // Rows are keyed by the flag name the kernel writes, not by the reader's
    // own flag table, and the row capacity is fixed: adding a feature flag
    // changes neither this layout nor what an older shell draws for a row.
    static constexpr unsigned RowCapacity = 128;
    static constexpr unsigned NameSize = 48;
    struct Value {
        char name[NameSize];
        char text[61];
        bool present, truncated, available, editable, runtime;
    };
    Value values[RowCapacity];
    uint32_t rowCount;
    uint64_t revision, proposal;
    unsigned editingIndex;  // the kernel's flag index; only the kernel reads it
    char editingName[NameSize];
    char state[48], history[96], proposed[ValueSize];
    bool shown, editing, busy;
    DesktopBuildFeatureArchive archive;
    static unsigned PreviewRows(unsigned bytes, unsigned columns) {
        return HeaderRows + 2 + (bytes && columns ? (bytes + columns - 1) / columns : 1);
    }
};

struct DesktopBuildCatalog {
    static constexpr unsigned Limit = 20;
    enum class Page : uint8_t { Summary, List, Confirm };
    enum class State : uint8_t { Loading, Unavailable, Trial, Confirmed, Previous, Saving };
    struct Row { char name[48]; bool running, selected, verified, approved; };
    Row rows[Limit];
    char target[48], message[64], approvedDate[11];
    uint64_t revision;
    unsigned count;
    Page page;
    State state;
    bool supported, accepting, approving, canAccept, canApprove, canSwitch;
    unsigned SummaryRows() const {
        return supported ? 1 + unsigned(canAccept || canApprove || canSwitch) +
            unsigned(approvedDate[0] != 0) + unsigned(message[0] != 0) : 0;
    }
};

struct DesktopBuildInfo {
    char id[BuildIdCapacity];
    char kernelCommit[BuildCommitCapacity];
    DesktopBuildProvenance initrd;
    uint64_t generation, uptimeSeconds;
    bool kernelDirty;
    DesktopBuildFeatures features;
    DesktopBuildCatalog catalog;
};

// RTX file sets encode the manifest's short assembly commit and tag in the
// payload ID. Using the running initrd's ID keeps the title correct after PREV.
inline void DesktopBuildPopupTitle(const DesktopBuildInfo& info, char (&title)[BuildIdCapacity])
{
    unsigned used = 0;
    const auto add = [&](const char* text, unsigned limit = BuildIdCapacity) {
        for (unsigned i = 0; i < limit && text[i] && used + 1 < sizeof(title); ++i)
            title[used++] = text[i];
        title[used] = 0;
    };
    add("Build");
    constexpr char prefix[] = "brook-rtx-smoke-";
    for (unsigned i = 0; i + 1 < sizeof(prefix); ++i)
        if (info.id[i] != prefix[i]) return;
    const char* commit = info.id + sizeof(prefix) - 1;
    for (unsigned i = 0; i < 8; ++i) {
        const char c = commit[i];
        if ((c < '0' || c > '9') && (c < 'a' || c > 'f')) return;
    }
    const char* suffix = commit + 8;
    if (*suffix && *suffix != '-') return;
    if (info.initrd.dirty && suffix[0] == '-' && suffix[1] == 'd' &&
        suffix[2] == 'i' && suffix[3] == 'r' && suffix[4] == 't' && suffix[5] == 'y')
        suffix += 6;
    const char* slug = *suffix == '-' ? suffix + 1 : suffix;
    const bool trial = info.catalog.state == DesktopBuildCatalog::State::Trial ||
        (info.catalog.state == DesktopBuildCatalog::State::Saving && info.catalog.accepting);
    add(": ");
    if (*slug) {
        add(slug, 48);
        if (!trial) add(" (");
    }
    if (!*slug || !trial) add(commit, 8);
    if (*slug && !trial) add(")");
    if (trial) add(" · trial");
}

inline bool DesktopBuildCommitValid(const char* text, unsigned length) {
    if (length != 40 && length != 64) return false;
    for (unsigned i = 0; i < length; ++i) {
        const char c = text[i];
        if ((c < '0' || c > '9') && (c < 'a' || c > 'f')) return false;
    }
    return true;
}

inline bool DesktopBuildTimestampValid(const char* text, unsigned length) {
    if (length != 20 || text[4] != '-' || text[7] != '-' || text[10] != 'T' ||
        text[13] != ':' || text[16] != ':' || text[19] != 'Z') return false;
    const auto number = [&](unsigned start, unsigned count) {
        unsigned value = 0;
        for (unsigned i = start; i < start + count; ++i) {
            if (text[i] < '0' || text[i] > '9') return 10000u;
            value = value * 10 + unsigned(text[i] - '0');
        }
        return value;
    };
    const unsigned year = number(0, 4), month = number(5, 2), day = number(8, 2);
    return year <= 9999 && month <= 12 && day <= 31 &&
           CalendarDateValid({{uint16_t(year), uint8_t(month)}, uint8_t(day)}) &&
           number(11, 2) < 24 && number(14, 2) < 60 && number(17, 2) < 60;
}

inline bool ParseDesktopBuildProvenance(const char* bytes, unsigned length, DesktopBuildProvenance& out) {
    out = {};
    if (!bytes || !length || length > BuildProvenanceLimit || bytes[length - 1] != '\n') return false;

    struct Line {
        const char* text;
        unsigned length;
        bool Is(const char* literal) const {
            unsigned i = 0;
            while (i < length && literal[i] && text[i] == literal[i]) ++i;
            return i == length && !literal[i];
        }
    };
    unsigned pos = 0;
    const auto line = [&]() {
        const unsigned start = pos;
        while (pos < length && bytes[pos] != '\n') ++pos;
        const Line result{bytes + start, pos - start};
        if (pos < length) ++pos;
        return result;
    };

    if (!line().Is("BROOK_BUILD_V1")) return false;
    const auto commit = line(), stamp = line(), timeSource = line(), tree = line();
    if (pos != length || !DesktopBuildCommitValid(commit.text, commit.length) ||
        !DesktopBuildTimestampValid(stamp.text, stamp.length) ||
        (!tree.Is("clean") && !tree.Is("dirty"))) return false;
    if (timeSource.Is("clock")) out.timestampSource = BuildTimestampSource::Clock;
    else if (timeSource.Is("source-date-epoch")) out.timestampSource = BuildTimestampSource::SourceDateEpoch;
    else return false;
    for (unsigned i = 0; i < commit.length; ++i) out.assemblyCommit[i] = commit.text[i];
    for (unsigned i = 0; i < stamp.length; ++i) out.assembledUtc[i] = stamp.text[i];
    out.dirty = tree.Is("dirty");
    return true;
}

} // namespace brook
