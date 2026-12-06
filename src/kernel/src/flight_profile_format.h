#pragma once

#include "flight_recorder.h"
#include "profiler_write_all.h"

namespace brook::flight {

constexpr uint32_t ProfileVersion = 1;
constexpr uint32_t MaxProfileCpus = 12;

enum ProfileIdentity : uint32_t {
    BootIdKnown = 1u << 0,
    StoredKernelDigestKnown = 1u << 1,
    CatalogIdKnown = 1u << 2,
};

struct ProfileHeader {
    char magic[8]{'B','R','K','F','L','T','0','1'};
    uint32_t version{ProfileVersion};
    uint32_t headerBytes{sizeof(ProfileHeader)};
    uint32_t cpuCount{}, identityFlags{};
    uint64_t cutoffUs{}, wallSeconds{}, catalogId{};
    char bootId[32]{};                  // Exact lowercase v3 ID, or all zero.
    uint8_t storedKernelDigest[32]{};   // Loader's stored file, raw or wrapped.
};
static_assert(sizeof(ProfileHeader) == 112);

enum class ProfileBlockKind : uint32_t { Cpu = 1, Chunk, Task, End };

struct ProfileBlock {
    ProfileBlockKind kind;
    uint32_t bytes;                     // Excludes this header.
};
struct ProfileCpu {
    uint32_t index, reserved{};
    Loss loss;
};
struct ProfileChunk {
    uint64_t baseUs;
    uint32_t records, reserved{};
};
struct ProfileTask {
    TaskToken token;
    uint32_t reserved{};
    TaskIdentity identity;
};
struct ProfileEnd {
    uint64_t records;
    uint32_t tasks, chunks;
};
static_assert(sizeof(ProfileBlock) == 8 && sizeof(ProfileCpu) == 56 &&
              sizeof(ProfileChunk) == 16 && sizeof(ProfileTask) == 56 &&
              sizeof(ProfileEnd) == 16);

template<class Writer>
int WriteProfile(const ProfileHeader& header, Snapshot* snapshots,
                 const TaskDirectory& directory, Writer write)
{
    if (!header.cpuCount || header.cpuCount > MaxProfileCpus) return -22;
    for (uint32_t cpu = 0; cpu < header.cpuCount; ++cpu)
        if (!snapshots[cpu].Active() || snapshots[cpu].EndUs() != header.cutoffUs) return -22;

    TaskToken used[MaxTaskSlots]{};
    ProfileEnd end{};
    auto writeBytes = [&](const void* data, uint32_t bytes) {
        return ProfilerWriteAll(write, static_cast<const char*>(data), bytes);
    };
    auto block = [&](ProfileBlockKind kind, const void* data, uint32_t bytes, uint32_t extra = 0) {
        const ProfileBlock prefix{kind, bytes + extra};
        if (int error = writeBytes(&prefix, sizeof(prefix))) return error;
        return writeBytes(data, bytes);
    };
    auto remember = [&](TaskToken token) {
        if (!token) return true;
        const unsigned slot = token & 0xfff;
        if (!slot || (used[slot - 1] && used[slot - 1] != token)) return false;
        used[slot - 1] = token;
        return true;
    };
    if (int error = writeBytes(&header, sizeof(header))) return error;
    for (uint32_t cpu = 0; cpu < header.cpuCount; ++cpu) {
        const ProfileCpu info{cpu, 0, snapshots[cpu].LossAtFreeze()};
        if (int error = block(ProfileBlockKind::Cpu, &info, sizeof(info))) return error;
        ChunkView view;
        while (snapshots[cpu].Next(view)) {
            const ProfileChunk chunk{view.baseUs, view.count};
            const uint32_t bytes = view.count * sizeof(CompactRecord);
            if (int error = block(ProfileBlockKind::Chunk, &chunk, sizeof(chunk), bytes)) return error;
            if (int error = writeBytes(view.records, bytes)) return error;
            for (uint32_t i = 0; i < view.count; ++i) {
                const auto& record = view.records[i];
                if ((record.Kind() != RecordKind::MarkerValue && !remember(record.task)) ||
                    (record.Kind() == RecordKind::Switch &&
                     !remember(static_cast<TaskToken>(record.payload)))) return -5;
            }
            end.records += view.count;
            ++end.chunks;
        }
    }
    for (const auto token : used) {
        if (!token) continue;
        ProfileTask task{token, 0, {}};
        if (!directory.ReadRetained(token, task.identity)) return -5;
        if (int error = block(ProfileBlockKind::Task, &task, sizeof(task))) return error;
        ++end.tasks;
    }
    return block(ProfileBlockKind::End, &end, sizeof(end));
}

struct Publication {
    int error;
    bool published;
};

// Only the original staging leaf may be discarded. Once renamed, an
// ambiguous directory flush leaves the visible file intact for inspection.
template<class Prepare, class Rename, class Sync, class Discard>
Publication PublishProfile(Prepare prepare, Rename rename, Sync sync, Discard discard)
{
    int error = prepare();
    if (!error) error = rename();
    if (!error) return {sync(), true};
    discard();
    return {error, false};
}

}
