#include <cassert>
#include <cstring>
#include <string_view>
#include <vector>

#include "../../shared/update/feature_flag_boot.h"
#include "monocypher-ed25519.h"

using namespace brook::features;

namespace {
uint8_t secret[64], signer[32];
const uint8_t esp[16] = {42};

bool Check(void* key, const uint8_t* message, size_t size, const uint8_t* signature) {
    return crypto_ed25519_check_strict(signature, static_cast<const uint8_t*>(key), message, size) == 0;
}

std::vector<uint8_t> Sign(uint64_t gen, std::string_view payload, std::string_view actor = "ian",
                          uint64_t requestTime = 1796083200) {
    std::vector<uint8_t> bytes(kHeaderBytes + payload.size() + kSignatureBytes);
    memcpy(bytes.data(), "BRKFEAT2", 8);
    BrookUpdatePut64(bytes.data() + 8, gen);
    memcpy(bytes.data() + 16, esp, sizeof(esp));
    BrookUpdatePut32(bytes.data() + 32, payload.size());
    BrookUpdatePut64(bytes.data() + 40, requestTime);
    assert(actor.size() <= kActorBytes);
    if (!actor.empty()) memcpy(bytes.data() + 48, actor.data(), actor.size());
    if (!payload.empty()) memcpy(bytes.data() + kHeaderBytes, payload.data(), payload.size());
    const size_t message = bytes.size() - kSignatureBytes;
    crypto_ed25519_sign(bytes.data() + message, secret, bytes.data(), message);
    return bytes;
}

Record View(const std::vector<uint8_t>& bytes) { return {bytes.data(), bytes.size()}; }
size_t Index(const char* label) {
    const size_t index = Lookup({label, strlen(label)});
    assert(index != kFlagCount);
    return index;
}

void Defaults() {
    for (size_t i = 0; i < kFlagCount; ++i) {
        const auto& flag = kFlags[i];
        assert(Index(flag.name) == i);
        assert(flag.description[0]);
        for (bool rtxDaily : {false, true}) {
            const auto* value = Default(flag, rtxDaily);
            assert(ValidateValue(flag, {value, strlen(value)}));
        }
    }
    assert(!strcmp(Default(kFlags[Index("nv-drm-bar1-mode")], true), "pool"));
    assert(!strcmp(Default(kFlags[Index("nv-drm-bar1-programs")], true), "bg3"));
    assert(!strcmp(Default(kFlags[Index("nv-drm-bar1-max-bo-kib")], true), "16384"));
    assert(!strcmp(Default(kFlags[Index("ext2-writeback-mib")], true), "16"));
    assert(!strcmp(Default(kFlags[Index("nv-drm-completion-irq")], true), "off"));
    assert(kFlags[Index("nv-gpu-perf-hold")].phase == Phase::Runtime);
}

void Decode() {
    auto good = Sign(7, "nv-drm-bar1-mode=pool\nnv-drm-bar1-programs=\n");
    Config config;
    assert(ParseRecord(View(good), esp, Check, signer, config) == Error::None);
    assert(config.generation == 7);
    assert(config.requestedAt == 1796083200 && Matches(config.actor, "ian"));
    for (const auto& actor : {"", "bad actor", "abcdefghijklmnopqrstuvwxyz123456"}) {
        const auto invalid = Sign(7, "", actor);
        assert(ParseRecord(View(invalid), esp, Check, signer, config) == Error::Format);
    }
    const auto noTime = Sign(7, "", "ian", 0);
    assert(ParseRecord(View(noTime), esp, Check, signer, config) == Error::Format);
    assert(ParseRecord(View(good), esp, Check, signer, config) == Error::None);
    assert(Matches(config.saved[Index("nv-drm-bar1-mode")], "pool"));
    const auto programs = config.saved[Index("nv-drm-bar1-programs")];
    assert(programs.data && programs.size == 0);
    assert(!config.saved[Index("nv-drm-pages")].data);

    const uint8_t otherEsp[16] = {43};
    assert(ParseRecord(View(good), otherEsp, Check, signer, config) == Error::Target);
    assert(config.generation == 0);
    good[kHeaderBytes] ^= 1;
    assert(ParseRecord(View(good), esp, Check, signer, config) == Error::Signature);

    for (const auto& invalid : {
        "nv-drm-pages=64K\n", "nv-drm-bar1-programs=,bg3\n",
        "nv-drm-bar1-programs=bg3,\n", "nv-drm-bar1-programs=../bg3\n",
        "nv-drm-bar1-max-bo-kib=01\n", "nv-drm-bar1-max-bo-kib=9999999999999999999999\n",
        "storage-barriers=false\n"}) {
        const auto signedInvalid = Sign(8, invalid);
        assert(ParseRecord(View(signedInvalid), esp, Check, signer, config) == Error::Value);
        assert(!config.generation);
    }
    const auto unknown = Sign(8, "enable-raw-boot-writes=on\n");
    assert(ParseRecord(View(unknown), esp, Check, signer, config) == Error::Key);
    const auto duplicate = Sign(8, "nv-drm-pages=2m\nnv-drm-pages=64k\n");
    assert(ParseRecord(View(duplicate), esp, Check, signer, config) == Error::Duplicate);
    const auto unfinished = Sign(8, "nv-drm-pages=2m");
    assert(ParseRecord(View(unfinished), esp, Check, signer, config) == Error::Format);
    const auto complete = Sign(91, "nv-drm-pages=2m\n");
    for (size_t cut = 1; cut < complete.size(); ++cut)
        assert(ParseRecord({complete.data(), cut}, esp, Check, signer, config) == Error::Format);
    auto badKey = Sign(8, "nv-drm-completion-irq=on\n");
    uint8_t wrongSigner[32]{};
    assert(ParseRecord(View(badKey), esp, Check, wrongSigner, config) == Error::Signature);
    auto oversized = Sign(8, std::string_view{});
    oversized.resize(kRecordMax + 1);
    assert(ParseRecord(View(oversized), esp, Check, signer, config) == Error::Format);
}

void LocalAndRemoteLanes() {
    uint8_t local[kRecordMax]{};
    constexpr char changes[] = "nv-drm-pages=64k\n";
    const auto bytes = EncodeLocalRecord(local, sizeof(local), esp, 12, 1796083200,
                                         {"ian", 3}, {changes, sizeof(changes) - 1});
    assert(bytes);
    Config config;
    assert(ParseLocalRecord({local, bytes}, esp, config) == Error::None);
    assert(config.origin == Origin::LocalDesktop && config.generation == 12);
    assert(Matches(config.actor, "ian") && Matches(config.saved[Index("nv-drm-pages")], "64k"));
    const auto localRef = Identify(config);
    TrialState localTrial{};
    assert(Stage(localTrial, localRef));
    const auto localAttempt = PlanBoot(localTrial, localRef, 5, BootMode::Normal);
    assert(localAttempt.provisional && Same(Effective(localAttempt, true), localRef));
    auto localBoot = localAttempt.next;
    assert(!Keep(localBoot, localRef, 5, {119999, true, false}));
    assert(Keep(localBoot, localRef, 5, {120000, true, false}));

    assert(ParseRecord({local, bytes}, esp, Check, signer, config) == Error::Format);
    assert(Select({local, bytes}, {}, esp, Check, signer, false).first == Error::Format);
    const auto signedRemote = Sign(12, changes);
    assert(ParseLocalRecord(View(signedRemote), esp, config) == Error::Format);
    assert(ParseRecord(View(signedRemote), esp, Check, signer, config) == Error::None);
    assert(config.origin == Origin::SignedRemote && !Same(Identify(config), localRef));

    const uint8_t otherEsp[16] = {99};
    assert(ParseLocalRecord({local, bytes}, otherEsp, config) == Error::Target);
    assert(ParseLocalRecord({local, bytes - 1}, esp, config) == Error::Format);
    local[kHeaderBytes] ^= 1;
    assert(ParseLocalRecord({local, bytes}, esp, config) == Error::Checksum);
    constexpr char invalid[] = "nv-drm-pages=32m\n";
    assert(!EncodeLocalRecord(local, sizeof(local), esp, 13, 1796083201,
                              {"ian", 3}, {invalid, sizeof(invalid) - 1}));
    assert(!EncodeLocalRecord(local, 1, esp, 13, 1796083201, {"ian", 3}, {}));
    assert(!EncodeLocalRecord(local, sizeof(local), esp, 13, 1796083201, {nullptr, 3}, {}));
}

void Recovery() {
    const auto prior = Sign(9, "nv-drm-pages=64k\n");
    auto latest = Sign(10, "nv-drm-pages=2m\n");
    assert(Select(View(prior), View(latest), esp, Check, signer, false).overrides.generation == 10);
    const auto reset = Sign(11, "");
    const auto selected = Select(View(latest), View(reset), esp, Check, signer, false);
    assert(selected.overrides.generation == 11 && !selected.overrides.saved[Index("nv-drm-pages")].data);
    latest.resize(latest.size() - 20);
    const auto torn = Select(View(prior), View(latest), esp, Check, signer, false);
    assert(torn.second == Error::Format && torn.overrides.generation == 9);
    const auto equal = Sign(9, "nv-drm-pages=4k\n");
    const auto conflict = Select(View(equal), View(prior), esp, Check, signer, false);
    assert(conflict.conflict && !conflict.overrides.generation);
    const auto mirror = Select(View(prior), View(prior), esp, Check, signer, false);
    assert(!mirror.conflict && mirror.overrides.generation == 9);
    const auto safe = Select(View(prior), View(reset), esp, Check, signer, true);
    assert(!safe.overrides.generation && safe.first == Error::Missing);
}
GenerationRef TrialRef(uint64_t generation, std::string_view value) {
    const auto signedRecord = Sign(generation, value);
    Config config;
    assert(ParseRecord(View(signedRecord), esp, Check, signer, config) == Error::None);
    return Identify(config);
}

void ProvisionalBoot() {
    const auto baseline = TrialRef(1, "nv-drm-pages=4k\n");
    const auto candidate = TrialRef(2, "nv-drm-pages=2m\n");
    const auto other = TrialRef(2, "nv-drm-pages=64k\n");
    TrialState state{};
    state.good = baseline;
    assert(Stage(state, candidate));
    assert(!Stage(state, other));
    const auto starting = PlanBoot(state, candidate, 17, BootMode::Normal);
    assert(starting.provisional && starting.commit);
    assert(starting.next.phase == TrialPhase::Booting);
    assert(Same(Effective(starting, false), baseline));
    assert(Same(Effective(starting, true), candidate));
    const auto wrong = PlanBoot(state, other, 17, BootMode::Normal);
    assert(!wrong.provisional && wrong.commit && wrong.next.phase == TrialPhase::Reverted);
    assert(Same(Effective(wrong, true), baseline));
    assert(!PlanBoot(state, candidate, 17, BootMode::Safe).commit);
    assert(!Effective(PlanBoot(state, candidate, 17, BootMode::BuildFallback), true).generation);

    auto booted = starting.next;
    assert(!Keep(booted, candidate, 17, {119999, true, false}));
    assert(!Keep(booted, candidate, 17, {120000, false, false}));
    assert(!Keep(booted, candidate, 17, {120000, true, true}));
    assert(!Keep(booted, candidate, 18, {120000, true, false}));
    assert(!Keep(booted, other, 17, {120000, true, false}));
    const auto crashed = PlanBoot(booted, candidate, 18, BootMode::Normal);
    assert(crashed.commit && !crashed.provisional && crashed.next.phase == TrialPhase::Reverted);
    assert(Same(Effective(crashed, true), baseline));
    auto reverted = crashed.next;
    assert(!Stage(reverted, candidate)); // a crash never silently retries the same generation
    assert(Stage(reverted, TrialRef(3, ""))); // reset is itself provisional

    assert(Keep(booted, candidate, 17, {120000, true, false}));
    const auto confirmed = PlanBoot(booted, {}, 18, BootMode::Normal);
    assert(!confirmed.commit && !confirmed.provisional);
    assert(Same(Effective(confirmed, false), candidate));
}

void TornTrialJournal() {
    const auto proposal = TrialRef(1, "nv-drm-pages=2m\n");
    TrialState state{};
    assert(Stage(state, proposal));
    const auto start = PlanBoot(state, proposal, 20, BootMode::Normal);
    uint8_t pending[kJournalBytes]{}, started[kJournalBytes]{};
    assert(EncodeJournal({4, state}, pending));
    assert(EncodeJournal({5, start.next}, started));
    const auto durable = NewestJournal({pending, sizeof(pending)}, {started, sizeof(started)});
    assert(durable.revision == 5 && durable.trial.phase == TrialPhase::Booting);
    assert(!PlanBoot(durable.trial, proposal, 21, BootMode::Normal).provisional);

    for (size_t offset = 0; offset < sizeof(started); ++offset) {
        const auto prior = NewestJournal({pending, sizeof(pending)}, {started, offset});
        assert(prior.revision == 4 && prior.trial.phase == TrialPhase::Pending);
        // On the original boot, a partially written attempt must use the defaults.
        assert(!Effective(start, false).generation);
    }
    auto kept = durable.trial;
    assert(Keep(kept, proposal, 20, {120000, true, false}));
    uint8_t accepted[kJournalBytes]{};
    assert(EncodeJournal({6, kept}, accepted));
    assert(NewestJournal({accepted, sizeof(accepted)}, {started, sizeof(started)}).revision == 6);
    assert(EncodeJournal({5, kept}, accepted));
    assert(!NewestJournal({accepted, sizeof(accepted)}, {started, sizeof(started)}).revision);
    started[97] ^= 1;
    assert(!DecodeJournal({started, sizeof(started)}).revision);
}

void BootHandoff() {
    brook::BootFeatureFiles files{};
    auto& good = files.local[0];
    good.size = EncodeLocalRecord(good.bytes, sizeof(good.bytes), esp, 1, 1796083200, {"ian", 3}, {});
    assert(good.size);
    Config parsed;
    assert(ParseLocalRecord(brook::features::View(good), esp, parsed) == Error::None);
    TrialState trial{};
    trial.good = Identify(parsed);

    const auto signedProposal = Sign(2, "nv-drm-pages=64k\n");
    auto& remote = files.remote[0];
    memcpy(remote.bytes, signedProposal.data(), signedProposal.size());
    remote.size = signedProposal.size();
    assert(ParseRecord(brook::features::View(remote), esp, Check, signer, parsed) == Error::None);
    assert(Stage(trial, Identify(parsed)));
    auto& primary = files.journal[0];
    assert(EncodeJournal({1, trial}, primary.bytes));
    primary.size = sizeof(primary.bytes);

    auto result = InspectBootFiles(files, esp, Check, signer);
    assert(result.journal.revision == 1 && result.good.generation == 1 && result.proposal.generation == 2);
    result = InspectBootFiles(files, esp, nullptr, nullptr);
    assert(result.good.generation == 1 && !result.proposal.generation);
    files.remote[0].size = brook::BootFeatureRecordMax + 1;
    assert(!InspectBootFiles(files, esp, Check, signer).proposal.generation);
    files.safe = 1;
    result = InspectBootFiles(files, esp, Check, signer);
    assert(result.safe && !result.journal.revision && !result.good.generation);
}

}

int main() {
    uint8_t seed[32]{};
    seed[0] = 7;
    crypto_ed25519_key_pair(secret, signer, seed);
    Defaults();
    Decode();
    LocalAndRemoteLanes();
    Recovery();
    ProvisionalBoot();
    TornTrialJournal();
    BootHandoff();
}
