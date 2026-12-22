#include <cassert>
#include <cstring>
#include <string_view>
#include <vector>
#include <utility>

#include "../../shared/update/feature_flag_boot.h"
#include "../../shared/update/feature_flag_trial2c.h"
#include "../../shared/update/feature_flag_journal_io.h"
#include "../../shared/update/feature_flag_history.h"
#include "../../kernel/src/feature_confirmation.h"
#include "../../kernel/src/guarded_feature_journal.h"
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

void Trial2cDefaults()
{
    const auto historical = std::string_view(
        "nv-drm-pages=2m\nnv-glass-fullscreen-copy=off\nnv-glass-extra-scanout=on\n"
        "wayland-shm-damage=on\nnv-glass-regional-draw=on\nnv-xwayland-dri3=on\n"
        "nv-drm-compression=on\nnv-glass-fast-release=off\nsched-yield-fast=on\n"
        "sched-wake-idle=off\nscheduler-policy=eevdf\nsched-yield-native=on\n"
        "nv-aux-frame-unlock=on\nnv-glass-import-cache=on\n");
    const auto record = Sign(40, historical);
    Config journal{};
    assert(ParseRecord(View(record), esp, Check, signer, journal) == Error::None);
    unsigned count = 0;
    for (unsigned i = 0; i < kFlagCount; ++i) {
        const auto& flag = kFlags[i];
        const auto image = Trial2cImageDefault(flag.name, Platform::Nvidia, flag.phase, Trial2cPreset::All);
        assert(bool(image.data) == bool(journal.saved[i].data));
        assert(Matches(image, journal.saved[i]));
        if (image.data) ++count;
        assert(!Trial2cImageDefault(flag.name, Platform::Nvidia, flag.phase, Trial2cPreset::None).data);
        assert(!Trial2cImageDefault(flag.name, Platform::Nvidia,
                                   flag.phase == Phase::Boot ? Phase::Runtime : Phase::Boot, Trial2cPreset::All).data);
        if (flag.platform == Platform::Nvidia)
            assert(!Trial2cImageDefault(flag.name, Platform::Intel, flag.phase, Trial2cPreset::All).data);
    }
    assert(count == 14);
    const Config empty{};
    assert(!Trial2cBootValue(empty, "nv-drm-pages", Platform::Nvidia, Phase::Boot, Trial2cPreset::None, false).data);
    assert(Matches(Trial2cBootValue(empty, "nv-drm-pages", Platform::Nvidia, Phase::Boot, Trial2cPreset::All, false), "2m"));
    assert(Matches(Trial2cBootValue(empty, "sched-wake-idle", Platform::Any, Phase::Boot, Trial2cPreset::All, false), "off"));
    assert(Matches(Trial2cBootValue(empty, "nv-aux-frame-unlock", Platform::Nvidia, Phase::Runtime, Trial2cPreset::All, false), "on"));
    assert(!RequestedAdmissions(empty));

    constexpr char throttle[] = "nv-glass-occluded-throttle";
    const auto& throttleFlag = kFlags[Index(throttle)];
    assert(throttleFlag.phase == Phase::Boot && throttleFlag.application == ApplyKind::Reboot);
    assert(throttleFlag.platform == Platform::Nvidia && strcmp(throttleFlag.currentDefault, "off") == 0);
    Config throttleChoice{};
    assert(ParseRecord(View(Sign(42, "nv-glass-occluded-throttle=on\n")),
                       esp, Check, signer, throttleChoice) == Error::None);
    assert(Matches(Trial2cBootValue(throttleChoice, throttle, Platform::Nvidia,
                                   Phase::Boot, Trial2cPreset::All, false), "on"));
    assert(!Trial2cBootValue(throttleChoice, throttle, Platform::Intel,
                            Phase::Boot, Trial2cPreset::All, false).data);
    assert(!Trial2cBootValue(throttleChoice, throttle, Platform::Nvidia,
                            Phase::Boot, Trial2cPreset::All, true).data);


    const auto off = Sign(41, "nv-xwayland-dri3=off\nnv-aux-frame-unlock=off\nnv-drm-pages=4k\n");
    Config explicitChoice{};
    assert(ParseRecord(View(off), esp, Check, signer, explicitChoice) == Error::None);
    for (const auto* name : {"nv-xwayland-dri3", "nv-aux-frame-unlock", "nv-drm-pages"}) {
        const auto index = Index(name);
        const auto phase = kFlags[index].phase;
        assert(Matches(Trial2cBootValue(explicitChoice, name, Platform::Nvidia, phase, Trial2cPreset::All, false),
                       explicitChoice.saved[index]));
        assert(!Trial2cBootValue(explicitChoice, name, Platform::Nvidia, phase, Trial2cPreset::All, true).data);
    }
    assert(!Trial2cBootValue(empty, "nv-glass-regional-draw", Platform::Nvidia, Phase::Boot, Trial2cPreset::All, true).data);


    constexpr struct {
        char marker;
        Trial2cPreset preset;
        const char* label;
        const char* omitted[6];
        unsigned omittedCount;
    } arms[] = {
        {'a', Trial2cPreset::WithoutScheduler, "2d-a",
         {"sched-wake-idle", "sched-yield-native", "sched-yield-fast"}, 3},
        {'b', Trial2cPreset::WithoutGlass, "2d-b",
         {"nv-glass-regional-draw", "nv-glass-extra-scanout", "wayland-shm-damage",
          "nv-glass-fast-release", "nv-glass-fullscreen-copy", "nv-aux-frame-unlock"}, 6},
        {'c', Trial2cPreset::WithoutDrm, "2d-c", {"nv-drm-pages", "nv-drm-compression"}, 2},
    };
    for (const auto& arm : arms) {
        assert(DecodeTrial2cPreset(arm.marker) == arm.preset);
        assert(strcmp(Trial2cPresetLabel(arm.preset), arm.label) == 0);
        unsigned included = 0;
        for (size_t index = 0; index < kFlagCount; ++index) {
            const auto& flag = kFlags[index];
            bool omitted = false;
            for (unsigned j = 0; j < arm.omittedCount; ++j)
                omitted |= strcmp(flag.name, arm.omitted[j]) == 0;
            const Text expected = omitted ? Text{} : journal.saved[index];
            const Text image = Trial2cImageDefault(flag.name, Platform::Nvidia, flag.phase, arm.preset);
            assert(bool(image.data) == bool(expected.data));
            assert(Matches(image, expected));
            if (image.data) ++included;
            assert(Matches(Trial2cBootValue(empty, flag.name, Platform::Nvidia, flag.phase,
                                            arm.preset, false), expected));
            assert(!Trial2cBootValue(journal, flag.name, Platform::Nvidia, flag.phase, arm.preset, true).data);
        }
        assert(included == 14 - arm.omittedCount);
        for (const auto* name : {"nv-xwayland-dri3", "nv-aux-frame-unlock", "nv-drm-pages"}) {
            const auto index = Index(name);
            assert(Matches(Trial2cBootValue(explicitChoice, name, Platform::Nvidia, kFlags[index].phase,
                                            arm.preset, false), explicitChoice.saved[index]));
        }
    }
    const auto attended = DecodeTrial2cPreset('4');
    assert(attended == Trial2cPreset::AttendedFour);
    assert(strcmp(Trial2cPresetLabel(attended), "2c-attended-four") == 0);
    unsigned attendedOverrides = 0;
    for (const auto& flag : kFlags) {
        const auto value = Trial2cImageDefault(flag.name, Platform::Nvidia, flag.phase, attended);
        if (!value.data) continue;
        ++attendedOverrides;
        if (strcmp(flag.name, "nv-drm-pages") == 0) assert(Matches(value, "2m"));
        else {
            assert(strcmp(flag.name, "nv-drm-compression") == 0 ||
                   strcmp(flag.name, "nv-xwayland-dri3") == 0 ||
                   strcmp(flag.name, "nv-glass-regional-draw") == 0);
            assert(Matches(value, "on"));
        }
        assert(!Trial2cBootValue(journal, flag.name, Platform::Nvidia, flag.phase, attended, true).data);
    }
    assert(attendedOverrides == 4);
    const auto occluded = Index("nv-glass-occluded-throttle");
    assert(kFlags[occluded].phase == Phase::Boot);
    assert(strcmp(kFlags[occluded].currentDefault, "off") == 0);
    assert(!Trial2cImageDefault(kFlags[occluded].name, Platform::Nvidia, Phase::Boot, attended).data);
    assert(Matches(Trial2cBootValue(explicitChoice, "nv-drm-pages", Platform::Nvidia,
                                   Phase::Boot, attended, false), "4k"));
    assert(DecodeTrial2cPreset('1') == Trial2cPreset::All);
    for (const char invalid : {'0', 'd', 'A', '\0'})
        assert(DecodeTrial2cPreset(invalid) == Trial2cPreset::None);

    brook::BootProtocol boot{};
    assert(!Trial2cBootScope(nullptr));
    assert(!Trial2cBootScope(&boot));
    boot.version = 5;
    boot.extensions = brook::BootExtensionTimingMagic;
    boot.timing.flags = brook::BootTimingBootStick;
    boot.bootStick.volumeValid = 1;
    boot.bootStick.set = BROOK_STICK_ROOT;
    boot.bootStick.trial = BROOK_STICK_TRIAL_NONE;
    assert(!Trial2cBootScope(&boot));
    boot.bootStick.set = 0x102; // The loader independently checks this confirmed PREV digest.
    for (unsigned trial : {BROOK_STICK_TRIAL_NONE, BROOK_STICK_TRIAL_UNCONFIRMED}) {
        boot.bootStick.trial = trial;
        boot.timing.flags = brook::BootTimingBootStick;
        assert(Trial2cBootScope(&boot));
        for (const uint32_t otherRoute : {brook::BootTimingFeatureFiles, brook::BootTimingCatalog,
                                         brook::BootTimingRecovery, brook::BootTimingGuardSlot,
                                         brook::BootTimingGuardEmergency}) {
            boot.timing.flags = brook::BootTimingBootStick | otherRoute;
            assert(!Trial2cBootScope(&boot));
            assert(!brook::BootHasFeatureFiles(&boot)); // A pending ROOT journal has no PREV admission.
        }
        boot.timing.flags = brook::BootTimingBootStick;
        const auto& eligible = brook::BootHasFeatureFiles(&boot) ? explicitChoice : empty;
        assert(!brook::BootFeatureSafeRequested(&boot));
        const auto prevValue = [&](Trial2cPreset selectedPreset) {
            return Trial2cBootValue(eligible, "nv-drm-pages", Platform::Nvidia, Phase::Boot,
                                    selectedPreset, brook::BootFeatureSafeRequested(&boot));
        };
        assert(Matches(prevValue(DecodeTrial2cPreset('1')), "2m"));
        assert(!prevValue(DecodeTrial2cPreset('c')).data);
        boot.timing.flags |= brook::BootTimingFeatureSafe;
        assert(brook::BootFeatureSafeRequested(&boot));
        assert(!prevValue(DecodeTrial2cPreset('1')).data);
    }
    boot.timing.flags = brook::BootTimingBootStick;
    boot.bootStick.trial = BROOK_STICK_TRIAL_MARK_FAILED;
    assert(!Trial2cBootScope(&boot));
    boot.bootStick.volumeValid = 0;
    boot.bootStick.trial = BROOK_STICK_TRIAL_UNCONFIRMED;
    assert(!Trial2cBootScope(&boot));
    boot.bootStick.volumeValid = 1;
    boot.bootStick.set = BROOK_STICK_ROOT;
    boot.bootStick.trial = BROOK_STICK_TRIAL_STARTED;
    assert(Trial2cBootScope(&boot)); // Legacy active trial can omit feature handoff.
    boot.bootStick.set = 0x101;      // Raw selector emitted by the managed legacy loader.
    assert(boot.bootStick.set == (BROOK_STICK_ROOT | BROOK_STICK_MANAGED));
    assert(Trial2cBootScope(&boot));
    assert(!brook::BootHasFeatureFiles(&boot));
    assert(Matches(Trial2cBootValue(empty, "nv-drm-pages", Platform::Nvidia, Phase::Boot,
                                   Trial2cBootScope(&boot) ? Trial2cPreset::All : Trial2cPreset::None, false), "2m"));
    assert(!Trial2cBootValue(empty, "nv-drm-pages", Platform::Nvidia, Phase::Boot,
                            Trial2cBootScope(&boot) ? Trial2cPreset::All : Trial2cPreset::None, true).data);
    assert(Matches(Trial2cBootValue(explicitChoice, "nv-drm-pages", Platform::Nvidia, Phase::Boot,
                                   Trial2cBootScope(&boot) ? Trial2cPreset::All : Trial2cPreset::None, false), "4k"));
    boot.bootStick.trial = BROOK_STICK_TRIAL_NONE;
    assert(!Trial2cBootScope(&boot));
    assert(Trial2cConfirmedAttendedScope(&boot, DecodeTrial2cPreset('4')));
    for (char marker : {'1', 'a', 'b', 'c', '?', '\0'})
        assert(!Trial2cConfirmedAttendedScope(&boot, DecodeTrial2cPreset(marker)));
    boot.timing.flags |= brook::BootTimingFeatureFiles;
    assert(Trial2cConfirmedAttendedScope(&boot, attended));
    for (uint32_t route : {brook::BootTimingCatalog, brook::BootTimingRecovery, brook::BootTimingGuardSlot, brook::BootTimingGuardEmergency}) {
        boot.timing.flags |= route;
        assert(!Trial2cConfirmedAttendedScope(&boot, attended));
        boot.timing.flags &= ~route;
    }
    boot.timing.flags &= ~brook::BootTimingFeatureFiles;
    boot.bootStick.volumeValid = 0;
    assert(!Trial2cConfirmedAttendedScope(&boot, attended));
    boot.bootStick.volumeValid = 1;
    for (const unsigned selector : {0x1u, 0x102u, 0x103u, 0x301u})
    {
        boot.bootStick.set = selector;
        assert(!Trial2cConfirmedAttendedScope(&boot, attended));
    }
    boot.bootStick.set = 0x101;
    for (unsigned raw : {0x100u, 0x102u, 0x103u, 0x104u, 0x301u, unsigned(BROOK_STICK_PREV)}) {
        boot.bootStick.set = raw;
        boot.bootStick.trial = BROOK_STICK_TRIAL_STARTED;
        assert(!Trial2cBootScope(&boot));
        if (raw != 0x102u) {
            boot.bootStick.trial = BROOK_STICK_TRIAL_UNCONFIRMED;
            assert(!Trial2cBootScope(&boot));
        }
    }
    boot.bootStick.set = 4;
    boot.bootStick.trial = BROOK_STICK_TRIAL_STARTED;
    assert(!Trial2cBootScope(&boot));
    boot.timing.flags |= brook::BootTimingCatalog;
    boot.bootCatalog.id = 42;
    boot.bootCatalog.trial = 41;
    boot.bootCatalog.platform = BROOK_BOOT_CATALOG_RTX;
    assert(Trial2cBootScope(&boot));
    boot.bootCatalog.platform = BROOK_BOOT_CATALOG_DELL;
    assert(!Trial2cBootScope(&boot));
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
    const auto& dpIdle = kFlags[Index("nv-dp-idle")];
    assert(Supports(dpIdle, true, false) && !Supports(dpIdle, false, true));
    assert(dpIdle.kind == Kind::Choice && dpIdle.phase == Phase::Boot && dpIdle.fixedImageDefault);
    assert(!strcmp(Default(dpIdle, false), "off") && !strcmp(Default(dpIdle, true), "off"));
    for (const char* time : {"off", "5", "10", "30"})
        assert(ValidateValue(dpIdle, {time, strlen(time)}));
    assert(!ValidateValue(dpIdle, {"300", 3}));
    const auto& io = kFlags[Index("logical-file-io")];
    assert(io.phase == Phase::Boot && io.kind == Kind::Switch);
    assert(!strcmp(Default(io, true), "off"));
    for (const char* name : {"nv-disp-usage-bounds", "nv-disp-rm", "nv-glass", "nv-drm-zcull-ctxsw"}) {
        const auto index = Index(name);
        const Flag& display = kFlags[index];
        assert(display.application == ApplyKind::Reboot && display.phase == Phase::Boot);
        assert(display.kind == Kind::Switch && !Supports(display, false, true));
        assert(Supports(display, true, false) && !strcmp(Default(display, false), "off"));
        assert(!strcmp(Default(display, true), !strcmp(name, "nv-glass") ? "on" : "off"));
        assert(!ResolveBootSwitch({}, false) && ResolveBootSwitch({}, true));
        assert(ResolveBootSwitch({"on", 2}, false) && !ResolveBootSwitch({"off", 3}, true));
        Config requested{};
        requested.saved[index] = {"on", 2};
        const auto needed = RequestedAdmissions(requested);
        assert(needed == AdmissionMask::Only(index));
        assert(!TrialReadyToKeep(needed, AdmissionMask{}, {kKeepAfterMs, true, false}));
        assert(TrialReadyToKeep(needed, needed, {kKeepAfterMs, true, false}));
    }
    constexpr char ctxsw[] = "nv-drm-zcull-ctxsw";
    const auto ctxswRecord = Sign(43, "nv-drm-zcull-ctxsw=on\n");
    Config ctxswConfig{};
    assert(ParseRecord(View(ctxswRecord), esp, Check, signer, ctxswConfig) == Error::None);
    assert(Matches(Trial2cBootValue(ctxswConfig, ctxsw, Platform::Nvidia,
                                  Phase::Boot, Trial2cPreset::None, false), "on"));
    assert(!Trial2cBootValue(ctxswConfig, ctxsw, Platform::Nvidia,
                           Phase::Boot, Trial2cPreset::None, true).data);
    assert(!Trial2cBootValue(ctxswConfig, ctxsw, Platform::Intel,
                           Phase::Boot, Trial2cPreset::None, false).data);
    assert(!Trial2cBootValue(ctxswConfig, ctxsw, Platform::Nvidia,
                           Phase::Runtime, Trial2cPreset::None, false).data);
    assert(ParseRecord(View(Sign(44, "nv-drm-zcull-ctxsw=maybe\n")),
                       esp, Check, signer, ctxswConfig) == Error::Value);
    const auto& uas = kFlags[Index("usb-uas")];
    assert(uas.application == ApplyKind::Reboot && uas.phase == Phase::Boot && uas.kind == Kind::Switch);
    assert(!strcmp(Default(uas, false), "off") && !strcmp(Default(uas, true), "on"));
    const Flag& compression = kFlags[Index("nv-drm-compression")];
    assert(compression.platform == Platform::Nvidia && compression.phase == Phase::Boot &&
           compression.kind == Kind::Switch);
    assert(!strcmp(Default(compression, false), "off") && !strcmp(Default(compression, true), "off"));
    const Flag& fastRelease = kFlags[Index("nv-glass-fast-release")];
    assert(fastRelease.platform == Platform::Nvidia && fastRelease.phase == Phase::Boot &&
           fastRelease.kind == Kind::Switch);
    assert(!strcmp(Default(fastRelease, false), "off") && !strcmp(Default(fastRelease, true), "off"));
    const Flag& blur = kFlags[Index("nv-glass-blur")];   // transparency on by default (Ian, 2 Dec)
    assert(blur.platform == Platform::Nvidia && blur.phase == Phase::Boot && blur.kind == Kind::Switch);
    assert(!strcmp(Default(blur, false), "on") && !strcmp(Default(blur, true), "on") && ValidateValue(blur, {"off", 3}));
    const Flag& rain = kFlags[Index("glass-rain")];   // 3 Dec: on by default, a no-op at idle load
    assert(rain.platform == Platform::Any && rain.phase == Phase::Boot && rain.kind == Kind::Switch);
    assert(!strcmp(Default(rain, false), "on") && !strcmp(Default(rain, true), "on") && ValidateValue(rain, {"off", 3}));
    const Flag& snow = kFlags[Index("glass-snow")];
    assert(Index("glass-snow") > Index("tpm-orderly-shutdown"));
    assert(snow.platform == Platform::Any && snow.phase == Phase::Boot && snow.kind == Kind::Switch);
    // 9 Dec: a default-on kill switch on the RTX daily profile; generic images stay off.
    assert(!strcmp(Default(snow, false), "off") && !strcmp(Default(snow, true), "on") &&
           ValidateValue(snow, {"on", 2}) && !ValidateValue(snow, {"auto", 4}));
    const Flag& latch = kFlags[Index("nv-glass-latch-ready")];   // int30n: on by default, "off" is the A/B control
    assert(latch.platform == Platform::Nvidia && latch.phase == Phase::Boot && latch.kind == Kind::Switch);
    assert(!strcmp(Default(latch, false), "on") && !strcmp(Default(latch, true), "on") && ValidateValue(latch, {"off", 3}));
    for (const char* name : {"sched-yield-fast", "sched-wake-idle"}) {   // int30p: on by default, "off" is the A/B control
        const Flag& sched = kFlags[Index(name)];
        assert(sched.platform == Platform::Any && sched.phase == Phase::Boot && sched.kind == Kind::Switch);
        assert(!strcmp(Default(sched, false), "on") && !strcmp(Default(sched, true), "on") && ValidateValue(sched, {"off", 3}));
    }
    const Flag& direct = kFlags[Index("nv-glass-direct-scanout")];
    assert(direct.phase == Phase::Boot && direct.application == ApplyKind::Reboot);
    assert(Supports(direct, true, false) && !Supports(direct, false, true));
    assert(!strcmp(Default(direct, true), "off") && ValidateValue(direct, {"on", 2}));
    const Flag& damage = kFlags[Index("wayland-shm-damage")];
    assert(damage.platform == Platform::Any && damage.phase == Phase::Boot);
    assert(!strcmp(Default(damage, true), "off") && ValidateValue(damage, {"on", 2}));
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
        "ext2-writeback-mib=17\n", "storage-barriers=false\n"}) {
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

void BootConsumerValues() {
    const auto encoded = Sign(19, "ext2-writeback-mib=0\next2-stream-io=off\nnv-drm-pages=64k\nnv-drm-gpu-stats=on\nsched-yield-native=on\nnv-aux-frame-unlock=on\nnv-glass-import-cache=off\n");
    Config config;
    assert(ParseRecord(View(encoded), esp, Check, signer, config) == Error::None);
    assert(Matches(BootOverride(config, "ext2-writeback-mib", Platform::Any), "0"));
    assert(Matches(BootOverride(config, "ext2-stream-io", Platform::Nvidia), "off"));
    assert(!BootOverride(config, "page-cache", Platform::Any).data);
    assert(!BootOverride(config, "unregistered", Platform::Any).data);
    assert(!BootOverride(config, "nv-drm-pages", Platform::Intel).data);
    assert(!BootOverride(config, "nv-drm-gpu-stats", Platform::Nvidia).data);
    assert(Matches(BootOverride(config, "nv-drm-pages", Platform::Nvidia), "64k"));
    assert(Matches(BootOverride(config, "sched-yield-native", Platform::Any), "on"));
    assert(Matches(BootOverride(config, "nv-aux-frame-unlock", Platform::Nvidia, Phase::Runtime), "on"));
    assert(Matches(BootOverride(config, "nv-glass-import-cache", Platform::Nvidia, Phase::Runtime), "off"));
    assert(!BootOverride(config, "nv-glass-import-cache", Platform::Intel, Phase::Runtime).data);
    assert(!BootOverride(config, "nv-aux-frame-unlock", Platform::Nvidia).data);
}

void TrialAdmission() {
    const auto encoded = Sign(20, "ext2-writeback-mib=0\next2-stream-io=off\n");
    Config config;
    assert(ParseRecord(View(encoded), esp, Check, signer, config) == Error::None);
    const auto writeback = AdmissionMask::Only(Index("ext2-writeback-mib"));
    const auto streaming = AdmissionMask::Only(Index("ext2-stream-io"));
    const auto both = RequestedAdmissions(config);
    assert(both == (writeback | streaming));
    assert(!TrialReadyToKeep(both, writeback, {120000, true, false}));
    assert(!TrialReadyToKeep(both, both, {119999, true, false}));
    assert(!TrialReadyToKeep(both, both, {120000, false, false}));
    assert(!TrialReadyToKeep(both, both, {120000, true, true}));
    assert(TrialReadyToKeep(both, both, {120000, true, false}));
    assert(TrialReadyToKeep(AdmissionMask{}, AdmissionMask{}, {120000, true, false})); // reset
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

struct JournalStorage {
    enum class Failure { None, Read, Write, Flush, Verify, CorruptReadback, LostWrite, LostFlush };
    std::vector<uint8_t> files[2];
    Failure failure = Failure::None;
    unsigned writes = 0;

    JournalIo Io() {
        return {this,
            [](void* context, unsigned slot, JournalBytes& out, size_t& size) {
                const auto& self = *static_cast<JournalStorage*>(context);
                if (self.failure == Failure::Read ||
                    (self.failure == Failure::Verify && self.writes))
                    return JournalRead::Error;
                const auto& bytes = self.files[slot];
                size = bytes.size();
                if (!size) return JournalRead::Missing;
                if (size <= sizeof(out)) {
                    memcpy(out, bytes.data(), size);
                    if (self.failure == Failure::CorruptReadback && self.writes) out[0] ^= 1;
                }
                return JournalRead::Present;
            },
            [](void* context, unsigned slot, const JournalBytes& bytes) {
                auto& self = *static_cast<JournalStorage*>(context);
                ++self.writes;
                if (self.failure == Failure::LostFlush) return true;
                const size_t length = self.failure == Failure::Write ? sizeof(bytes) / 2 : sizeof(bytes);
                self.files[slot].assign(bytes, bytes + length);
                return self.failure != Failure::Write && self.failure != Failure::LostWrite;
            },
            [](void* context) {
                const auto failure = static_cast<JournalStorage*>(context)->failure;
                return failure != Failure::Flush && failure != Failure::LostFlush;
            }};
    }
};

void JournalCommit() {
    const auto candidate = TrialRef(1, "nv-drm-pages=64k\n");
    TrialState pending{};
    assert(Stage(pending, candidate));
    JournalStorage initial;
    assert(PersistJournal(initial.Io(), {}, pending) == JournalWrite::Committed);
    assert(DecodeJournal(View(initial.files[0])).revision == 1 && initial.files[1].empty());
    initial.writes = 0;

    const Journal expected{1, pending};
    const auto plan = PlanBoot(pending, candidate, 123, BootMode::Normal);
    const auto committed = PersistJournal(initial.Io(), expected, plan.next);
    assert(committed == JournalWrite::Committed);
    assert(DecodeJournal(View(initial.files[1])).trial.phase == TrialPhase::Booting);
    assert(Same(Effective(plan, committed == JournalWrite::Committed), candidate));
    const auto original = initial.files[0];
    assert(PersistJournal(initial.Io(), expected, plan.next) == JournalWrite::Stale);
    assert(initial.files[0] == original && initial.writes == 1);

    auto kept = plan.next;
    assert(Keep(kept, candidate, 123, {120000, true, false}));
    auto conflict = initial;
    JournalBytes alternate{};
    assert(EncodeJournal({2, kept}, alternate));
    conflict.files[0].assign(alternate, alternate + sizeof(alternate));
    assert(PersistJournal(conflict.Io(), {2, plan.next}, kept) == JournalWrite::Stale);
    assert(conflict.writes == 1);
    assert(PersistJournal(initial.Io(), {2, plan.next}, kept) == JournalWrite::Committed);
    assert(DecodeJournal(View(initial.files[0])).trial.phase == TrialPhase::Kept);
    assert(DecodeJournal(View(initial.files[1])).revision == 2);

    for (const auto& failure : {
        std::pair{JournalStorage::Failure::Read, JournalWrite::ReadFailed},
        std::pair{JournalStorage::Failure::Write, JournalWrite::WriteFailed},
        std::pair{JournalStorage::Failure::Flush, JournalWrite::FlushFailed},
        std::pair{JournalStorage::Failure::Verify, JournalWrite::VerifyFailed},
        std::pair{JournalStorage::Failure::CorruptReadback, JournalWrite::VerifyFailed}}) {
        JournalStorage broken;
        broken.files[0] = original;
        broken.failure = failure.first;
        const auto written = PersistJournal(broken.Io(), expected, plan.next);
        assert(written == failure.second);
        assert(!Effective(plan, written == JournalWrite::Committed).generation);
        assert(broken.files[0] == original);
        if (failure.first == JournalStorage::Failure::Write) {
            assert(!DecodeJournal(View(broken.files[1])).revision);
            broken.failure = JournalStorage::Failure::None;
            assert(PersistJournal(broken.Io(), expected, plan.next) == JournalWrite::Committed);
            assert(DecodeJournal(View(broken.files[1])).revision == 2);
        }
    }

    JournalStorage invalid;
    invalid.files[0] = {1};
    assert(PersistJournal(invalid.Io(), {}, pending) == JournalWrite::Invalid);
    assert(PersistJournal(invalid.Io(), {UINT64_MAX, pending}, pending) == JournalWrite::Invalid);
    assert(!invalid.writes);
}

void GuardedGlassCommit() {
    const auto oldPolicy = TrialRef(1, "nv-glass-blur=off\n");
    const auto newPolicy = TrialRef(2, "nv-glass-blur=on\n");
    TrialState old{}, kept{};
    assert(KeepRuntime(old, oldPolicy));
    kept = old;
    assert(KeepRuntime(kept, newPolicy));
    const PreparedFeatureKeep prepared{{1, old}, {2, kept}};
    JournalStorage initial;
    assert(PersistJournal(initial.Io(), {}, old) == JournalWrite::Committed);
    initial.writes = 0;

    // Both inactive proposal and current good records are present and authenticated.
    const auto hasRecord = [&](const GenerationRef& id) {
        return Same(id, oldPolicy) || Same(id, newPolicy);
    };
    const auto authorize = [] { return true; };
    const auto verify = [&](JournalStorage& store, const GenerationRef& expected) {
        Journal selected{};
        assert(ReadGuardedJournal(store.Io(), selected));
        assert(Same(Effective(PlanBoot(selected.trial, {}, 7, BootMode::Normal), false), expected));
    };
    auto rejected = initial;
    bool cutoff = false;
    assert(PublishPreparedFeature(rejected.Io(), prepared, hasRecord, [&] {
        cutoff = true;
        return false;
    }) == GuardedKeep::Unpublished);
    assert(cutoff && !rejected.writes);
    verify(rejected, oldPolicy);

    auto stale = initial;
    TrialState pending = old;
    assert(Stage(pending, newPolicy));
    assert(PersistJournal(stale.Io(), prepared.previous, pending) == JournalWrite::Committed);
    cutoff = false;
    assert(PublishPreparedFeature(stale.Io(), prepared, hasRecord, [&] {
        cutoff = true;
        return true;
    }) == GuardedKeep::Conflict);
    assert(!cutoff && stale.writes == 1);
    assert(ReconcilePreparedFeature(stale.Io(), prepared, hasRecord) == GuardedKeep::Unknown);

    using Failure = JournalStorage::Failure;
    for (const auto& [failure, landed] : {
        std::pair{Failure::Write, false}, std::pair{Failure::LostFlush, false},
        std::pair{Failure::LostWrite, true}, std::pair{Failure::Flush, true},
        std::pair{Failure::Verify, true}}) {
        auto lost = initial;
        lost.failure = failure;
        assert(PublishPreparedFeature(lost.Io(), prepared, hasRecord, authorize) == GuardedKeep::Unknown);
        assert(lost.writes == 1 && lost.files[0] == initial.files[0]);
        lost.failure = Failure::Flush;
        assert(ReconcilePreparedFeature(lost.Io(), prepared, hasRecord) == GuardedKeep::Unknown);
        lost.failure = Failure::None;
        verify(lost, landed ? newPolicy : oldPolicy);
        assert(ReconcilePreparedFeature(lost.Io(), prepared, hasRecord) ==
               (landed ? GuardedKeep::Kept : GuardedKeep::Unpublished));
        if (landed) {
            const auto missingCandidate = [&](const GenerationRef& id) { return Same(id, oldPolicy); };
            assert(ReconcilePreparedFeature(lost.Io(), prepared, missingCandidate) == GuardedKeep::Unknown);
        }
        assert(lost.writes == 1);  // reconciliation never compensates with another selector write
    }
    assert(PublishPreparedFeature(initial.Io(), prepared, hasRecord, authorize) == GuardedKeep::Kept);
    verify(initial, newPolicy);
}

void DurableGlassIdentity() {
    GlassKeepIdentity identity;
    using brook::FeatureConfirmationCompletion;
    uint64_t resultId = 0;
    assert(identity.Check(0) == -22 && identity.Check(1) == -2);

    // A failed/declined local setup leaves the retained slot unchanged.
    FeatureConfirmationCompletion local{11, 96, 0, -16};
    assert(local.Matches(11, 96) && !local.Matches(12, 96));
    assert(local.Read(&resultId) == -16 && resultId == 0);
    assert(identity.latest == 0);

    const auto selected = TrialRef(1, "nv-glass-blur=off\n");
    const auto candidate = TrialRef(2, "nv-glass-blur=on\n");
    TrialState established{};
    assert(KeepRuntime(established, selected));
    auto planned = established;
    assert(KeepRuntime(planned, candidate));
    const auto first = identity.Admit();
    local = {11, 97, first, 0};
    assert(local.Matches(11, 97) && !local.Matches(11, 96));
    assert(local.Read(&resultId) == 0 && resultId == first && identity.Check(resultId) == 0);

    // A signed retry after a definite nonpublication may plan the same
    // selector generation. Its receipt cannot alias the local completion.
    auto remote = established;
    assert(KeepRuntime(remote, candidate) && remote.good.generation == planned.good.generation);
    const auto second = identity.Admit();
    assert(second != first && identity.Check(second) == 0 && identity.Check(first) == -116);
    assert(local.Read(&resultId) == 0 && resultId == first);
    // Replaying a kept signed record cannot offer another candidate or
    // advance the ID. A polling remote with the first ID stays stale.
    assert(!KeepRuntime(remote, candidate) && identity.latest == second);
    assert(identity.Check(first) == -116);

    unsigned checkedReads = 0;
    const auto reconcile = [&](uint64_t expected, bool unknown, bool authorized) {
        if (const int error = identity.CheckReconcile(expected, unknown, authorized)) return error;
        ++checkedReads;
        return 0;
    };
    assert(reconcile(0, true, true) == -22 && checkedReads == 0);
    assert(reconcile(first, true, true) == -116 && checkedReads == 0);
    assert(reconcile(second, true, false) == -1 && checkedReads == 0);
    assert(reconcile(second, false, true) == -22 && checkedReads == 0);
    assert(reconcile(second, true, true) == 0 && checkedReads == 1);
    assert(reconcile(second, false, true) == -22 && checkedReads == 1);

    // A later generic success retains its original result semantics, but
    // the typed query cannot read it as a durable Glass admission.
    local = {11, 98, 0, 0};
    assert(!local.Matches(11, 97) && local.Matches(11, 98));
    assert(local.Read(nullptr) == 0 && local.Read(&resultId) == -22);
    assert(identity.latest == second);

    assert(ParseGlassKeepIdentity("1", resultId) && resultId == 1);
    assert(ParseGlassKeepIdentity("2147483647", resultId) && resultId == GlassKeepIdentity::Max);
    for (const char* bad : {"", "0", "-1", " 1", "1 ", "1 2", "2147483648", "18446744073709551616"})
        assert(!ParseGlassKeepIdentity(bad, resultId));
    identity.latest = GlassKeepIdentity::Max;
    assert(!identity.CanAdmit() && !identity.Admit() && identity.latest == GlassKeepIdentity::Max);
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
    assert(result.Selected(false).generation == 1 && result.Selected(true).generation == 1);
    const auto attempt = PlanBoot(result.journal.trial, Identify(result.proposal), 2, BootMode::Normal);
    assert(EncodeJournal({2, attempt.next}, primary.bytes));
    result = InspectBootFiles(files, esp, Check, signer);
    assert(result.Selected(false).generation == 1 && result.Selected(true).generation == 2);
    result = InspectBootFiles(files, esp, nullptr, nullptr);
    assert(result.good.generation == 1 && !result.proposal.generation);
    assert(result.Selected(true).generation == 1);
    files.remote[0].size = brook::BootFeatureRecordMax + 1;
    assert(!InspectBootFiles(files, esp, Check, signer).proposal.generation);
    files.safe = 1;
    result = InspectBootFiles(files, esp, Check, signer);
    assert(result.safe && !result.journal.revision && !result.good.generation);
}

void FeatureRecordCompatibility() {
    constexpr auto keepKnown = UnknownKeys::KeepKnown;
    const auto mixed = Sign(1, "future-v3=on\nsched-yield-fast=off\nfuture-config=a=b\n");
    const auto oldCompatible = Sign(2, "sched-yield-fast=off\n");
    Config parsed{};
    assert(ParseRecord(View(mixed), esp, Check, signer, parsed) == Error::Key);
    assert(ParseRecord(View(oldCompatible), esp, Check, signer, parsed) == Error::None);
    assert(ParseRecord(View(mixed), esp, Check, signer, parsed, keepKnown) == Error::None);
    assert(parsed.unrecognized == 2 && parsed.raw == mixed.data() && parsed.bytes == mixed.size());
    assert(Matches(BootOverride(parsed, "sched-yield-fast", Platform::Any), "off"));

    const auto validId = Identify(parsed);
    brook::BootFeatureFiles files{};
    auto& record = files.remote[0];
    assert(mixed.size() <= sizeof(record.bytes));
    memcpy(record.bytes, mixed.data(), mixed.size());
    record.size = mixed.size();
    auto& journal = files.journal[0];
    journal.size = sizeof(journal.bytes);
    TrialState trial{};
    assert(KeepRuntime(trial, validId));
    assert(EncodeJournal({1, trial}, journal.bytes));
    auto inspected = InspectBootFiles(files, esp, Check, signer);
    assert(Same(Identify(inspected.good), validId));
    assert(inspected.Selected(false).unrecognized == 2);
    assert(Matches(BootOverride(inspected.Selected(true), "sched-yield-fast", Platform::Any), "off"));
    files.safe = 1;
    assert(!InspectBootFiles(files, esp, Check, signer).Selected(false).generation);
    files.safe = 0;
    record.bytes[kHeaderBytes] ^= 1;
    assert(!InspectBootFiles(files, esp, Check, signer).Selected(false).generation);
    const auto substituted = Sign(1, "sched-yield-fast=off\nfuture-v3=off\n");
    memcpy(record.bytes, substituted.data(), substituted.size());
    record.size = substituted.size();
    assert(!InspectBootFiles(files, esp, Check, signer).Selected(false).generation);

    // A new writer may stage unknown keys before a downgrade. This kernel can
    // identify the attempted record but can only apply the previous good one.
    const auto futureTrial = Sign(3, "sched-yield-fast=on\nfuture-feature=on\n");
    memcpy(record.bytes, futureTrial.data(), futureTrial.size());
    record.size = futureTrial.size();
    assert(ParseRecord(View(futureTrial), esp, Check, signer, parsed, keepKnown) == Error::None);
    const auto proposalId = Identify(parsed);
    memcpy(files.remote[1].bytes, oldCompatible.data(), oldCompatible.size());
    files.remote[1].size = oldCompatible.size();
    assert(ParseRecord(View(oldCompatible), esp, Check, signer, parsed) == Error::None);
    trial.good = Identify(parsed);
    assert(Stage(trial, proposalId));
    assert(EncodeJournal({2, trial}, journal.bytes));
    inspected = InspectBootFiles(files, esp, Check, signer);
    assert(inspected.Selected(false).generation == 2);
    const auto attempt = PlanBoot(trial, proposalId, 3, BootMode::Normal);
    assert(EncodeJournal({3, attempt.next}, journal.bytes));
    inspected = InspectBootFiles(files, esp, Check, signer);
    assert(Same(Identify(inspected.proposal), proposalId));
    assert(inspected.Selected(true).generation == 2);
    const auto revert = PlanBoot(attempt.next, proposalId, 4, BootMode::Normal);
    assert(revert.next.phase == TrialPhase::Reverted && Same(revert.fallback, trial.good));

    const std::pair<const char*, Error> invalid[] = {
        {"new-key=on\nsched-yield-fast=maybe\n", Error::Value},
        {"new-key=on\nnew-key=off\n", Error::Duplicate},
        {"NEW-KEY=on\n", Error::Key},
        {"new-key=\t\n", Error::Value},
        {"new-key=on", Error::Format},
    };
    for (const auto& [payload, error] : invalid) {
        assert(ParseRecord(View(Sign(5, payload)), esp, Check, signer, parsed, keepKnown) == error);
        assert(!parsed.generation);
    }

    // Model a CRC-checked local record written by the other registry. The
    // current local writer must continue to reject requests for unknown keys.
    constexpr char localPayload[] = "future-gate=on\nsched-yield-fast=off\n";
    auto local = Sign(6, localPayload);
    local.resize(kHeaderBytes + sizeof(localPayload) - 1 + kLocalChecksumBytes);
    memcpy(local.data(), "BRKLOC01", 8);
    const auto body = local.size() - kLocalChecksumBytes;
    BrookUpdatePut32(local.data() + body, BrookUpdateCrc(local.data(), body));
    assert(ParseLocalRecord(View(local), esp, parsed, keepKnown) == Error::None);
    assert(parsed.unrecognized == 1 && parsed.generation == 6);
    assert(Matches(BootOverride(parsed, "sched-yield-fast", Platform::Any), "off"));
    assert(ParseLocalRecord(View(local), esp, parsed) == Error::Key);
    uint8_t output[kRecordMax];
    assert(!EncodeLocalRecord(output, sizeof(output), esp, 6, 1796083200, {"ian", 3},
                              {localPayload, sizeof(localPayload) - 1}));
    local[kHeaderBytes] ^= 1;
    assert(ParseLocalRecord(View(local), esp, parsed, keepKnown) == Error::Checksum);
}

}

static void DurableHistory() {
    const auto oldBytes = Sign(1, "ext2-writeback-mib=16\n", "first", 1796083200);
    const auto newBytes = Sign(2, "ext2-writeback-mib=0\n", "second", 1796083320);
    Config oldConfig{}, newConfig{};
    const Record oldRecord{oldBytes.data(), oldBytes.size()};
    const Record newRecord{newBytes.data(), newBytes.size()};
    assert(ParseRecord(oldRecord, esp, Check, signer, oldConfig) == Error::None);
    assert(ParseRecord(newRecord, esp, Check, signer, newConfig) == Error::None);
    const auto oldRef = Identify(oldConfig);
    const auto newRef = Identify(newConfig);
    const Journal booting{9, {oldRef, newRef, 57, TrialPhase::Booting}};
    const Journal kept{10, {newRef, newRef, 57, TrialPhase::Kept}};
    auto entry = HistoryOutcome(kept, booting);
    assert(entry.beforeKnown && Same(entry.before, oldRef));
    entry.beforeRecord = oldRecord;
    entry.proposedRecord = newRecord;
    HistoryBytes bytes{};
    assert(EncodeHistory(entry, bytes));

    const auto decoded = DecodeHistory({bytes, sizeof(bytes)});
    assert(decoded.outcome.revision == 10 && decoded.outcome.trial.phase == TrialPhase::Kept);
    assert(decoded.beforeKnown && Same(decoded.before, oldRef));
    Config savedBefore{}, savedAfter{};
    assert(ParseRecord(decoded.beforeRecord, esp, Check, signer, savedBefore) == Error::None);
    assert(ParseRecord(decoded.proposedRecord, esp, Check, signer, savedAfter) == Error::None);
    const auto index = Lookup({"ext2-writeback-mib", sizeof("ext2-writeback-mib") - 1});
    assert(Matches(savedBefore.saved[index], "16") && Matches(savedAfter.saved[index], "0"));
    assert(Matches(savedAfter.actor, "second") && savedAfter.requestedAt == 1796083320);

    for (BrookUpdateSize len = 0; len < sizeof(bytes); ++len)
        assert(!DecodeHistory({bytes, len}).outcome.revision);
    bytes[kHistoryHeader + kRecordMax + 3] ^= 1;
    assert(!DecodeHistory({bytes, sizeof(bytes)}).outcome.revision);
    BrookUpdatePut32(bytes + sizeof(bytes) - 4, BrookUpdateCrc(bytes, sizeof(bytes) - 4));
    assert(!DecodeHistory({bytes, sizeof(bytes)}).outcome.revision); // reference still pins the signed bytes
    entry.beforeRecord = newRecord;
    assert(!EncodeHistory(entry, bytes));

    const Journal reverted{10, {oldRef, newRef, 57, TrialPhase::Reverted}};
    auto abandoned = HistoryOutcome(reverted, {});
    assert(abandoned.beforeKnown && Same(abandoned.before, oldRef));
    assert(EncodeHistory(abandoned, bytes));
    assert(DecodeHistory({bytes, sizeof(bytes)}).outcome.trial.phase == TrialPhase::Reverted);
    const auto unknown = HistoryOutcome(kept, {});
    assert(!unknown.beforeKnown && EncodeHistory(unknown, bytes));
    assert(!DecodeHistory({bytes, sizeof(bytes)}).beforeKnown);
    assert(!EncodeHistory(HistoryOutcome(booting, {}), bytes));
}

static void LegacyAuxJournalMigration() {
    constexpr char unlock[] = "nv-aux-frame-unlock";
    constexpr char cache[] = "nv-glass-import-cache";
    constexpr char boot[] = "highres-deadline";
    const auto auxMask = (AdmissionMask::Only(Index(unlock))) | (AdmissionMask::Only(Index(cache)));
    const auto bootMask = AdmissionMask::Only(Index(boot));
    // BRKFEAT2 stores textual names and values, not their former apply kind.
    const auto kept = Sign(30, "nv-aux-frame-unlock=off\nnv-glass-import-cache=on\nhighres-deadline=off\n");
    const auto pending = Sign(31, "nv-aux-frame-unlock=on\nnv-glass-import-cache=off\nhighres-deadline=on\n");
    const auto runtime = Sign(32, "nv-aux-frame-unlock=on\nnv-glass-import-cache=on\nhighres-deadline=off\n");
    Config old{}, next{}, edit{};
    assert(ParseRecord(View(kept), esp, Check, signer, old) == Error::None);
    assert(ParseRecord(View(pending), esp, Check, signer, next) == Error::None);
    assert(ParseRecord(View(runtime), esp, Check, signer, edit) == Error::None);
    const auto good = Identify(old);
    const auto proposed = Identify(next);
    const auto changed = CompareFeatures(old, next);
    assert(changed.boot == bootMask && changed.runtime == auxMask);
    assert(RequestedAdmissions(next) == (auxMask | bootMask));
    assert(!TrialReadyToKeep(RequestedAdmissions(next), auxMask, {kKeepAfterMs, true, false}));

    brook::BootFeatureFiles files{};
    memcpy(files.remote[0].bytes, kept.data(), kept.size());
    files.remote[0].size = kept.size();
    memcpy(files.remote[1].bytes, pending.data(), pending.size());
    files.remote[1].size = pending.size();
    files.journal[0].size = sizeof(files.journal[0].bytes);
    TrialState trial{};
    assert(KeepRuntime(trial, good));
    assert(Stage(trial, proposed));

    const auto verifySelected = [&](bool committed, GenerationRef id, bool newValues) {
        auto decoded = InspectBootFiles(files, esp, Check, signer);
        const auto selected = decoded.Selected(committed);
        assert(Same(Identify(selected), id));
        assert(!BootOverride(selected, unlock, Platform::Nvidia).data);
        assert(!BootOverride(selected, unlock, Platform::Intel, Phase::Runtime).data);
        assert(Matches(BootOverride(selected, unlock, Platform::Nvidia, Phase::Runtime), newValues ? "on" : "off"));
        assert(Matches(BootOverride(selected, cache, Platform::Nvidia, Phase::Runtime), newValues ? "off" : "on"));
        assert(Matches(BootOverride(selected, boot, Platform::Any), newValues ? "on" : "off"));
    };
    assert(!KeepRuntime(trial, Identify(edit)));
    assert(trial.phase == TrialPhase::Pending && Same(trial.good, good) && Same(trial.proposal, proposed));
    assert(EncodeJournal({8, trial}, files.journal[0].bytes));
    verifySelected(false, good, false);
    verifySelected(true, good, false);

    auto attempt = PlanBoot(trial, proposed, 300, BootMode::Normal);
    assert(attempt.commit && attempt.provisional);
    files.flags = brook::BootFeatureAttemptCommitted;
    assert(EncodeJournal({9, attempt.next}, files.journal[0].bytes));
    verifySelected(true, proposed, true);
    assert(!KeepRuntime(attempt.next, Identify(edit)));
    assert(attempt.next.phase == TrialPhase::Booting && attempt.next.attempt == 300);

    const auto rollback = PlanBoot(attempt.next, proposed, 301, BootMode::Normal);
    assert(rollback.next.phase == TrialPhase::Reverted && Same(rollback.fallback, good));
    assert(EncodeJournal({10, rollback.next}, files.journal[0].bytes));
    verifySelected(true, good, false);
}

static void SignedFeatureRouting() {
    Config saved{}, proposal{};
    const auto stats = Index("nv-drm-gpu-stats");
    const auto hold = Index("nv-gpu-perf-hold");
    const auto bar = Index("nv-drm-bar1-programs");
    saved.saved[stats] = {"off", 3};
    saved.saved[bar] = {"", 0};
    proposal = saved;
    auto changes = CompareFeatures(saved, proposal);
    assert(!changes.boot && !changes.runtime);

    proposal.saved[stats] = {}; // reset to the image value
    proposal.saved[hold] = {"busy", 4};
    changes = CompareFeatures(saved, proposal);
    assert(!changes.boot && changes.runtime == ((AdmissionMask::Only(stats)) | (AdmissionMask::Only(hold))));

    proposal.saved[bar] = {}; // removing an explicit empty list is a boot edit
    changes = CompareFeatures(saved, proposal);
    assert(changes.boot == (AdmissionMask::Only(bar)) && changes.runtime);
}

static void DurableRuntimeCommit() {
    const auto firstRecord = Sign(1, "nv-drm-gpu-stats=on\n");
    const auto secondRecord = Sign(2, "nv-drm-gpu-stats=off\n");
    Config first{}, second{};
    assert(ParseRecord(View(firstRecord), esp, Check, signer, first) == Error::None);
    assert(ParseRecord(View(secondRecord), esp, Check, signer, second) == Error::None);
    const auto firstRef = Identify(first), secondRef = Identify(second);
    TrialState state{};
    assert(KeepRuntime(state, firstRef));
    assert(state.phase == TrialPhase::Kept && state.attempt == kRuntimeCommit);
    assert(!KeepRuntime(state, firstRef));
    assert(HistoryOutcome({1, state}, {}).beforeKnown);

    JournalStorage disk;
    assert(PersistJournal(disk.Io(), {}, state) == JournalWrite::Committed);
    const Journal prior{1, state};
    assert(KeepRuntime(state, secondRef));
    disk.failure = JournalStorage::Failure::Write;
    assert(PersistJournal(disk.Io(), prior, state) == JournalWrite::WriteFailed);
    assert(Same(NewestJournal(View(disk.files[0]), View(disk.files[1])).trial.good, firstRef));
    disk.failure = JournalStorage::Failure::None;
    assert(PersistJournal(disk.Io(), prior, state) == JournalWrite::Committed);

    brook::BootFeatureFiles files{};
    memcpy(files.remote[0].bytes, firstRecord.data(), firstRecord.size());
    files.remote[0].size = firstRecord.size();
    memcpy(files.remote[1].bytes, secondRecord.data(), secondRecord.size());
    files.remote[1].size = secondRecord.size();
    for (unsigned i = 0; i < 2; ++i) {
        memcpy(files.journal[i].bytes, disk.files[i].data(), disk.files[i].size());
        files.journal[i].size = disk.files[i].size();
    }
    const auto boot = InspectBootFiles(files, esp, Check, signer);
    const auto plan = PlanBoot(boot.journal.trial, secondRef, 3, BootMode::Normal);
    assert(!plan.commit && !plan.provisional && Same(plan.fallback, secondRef));
    assert(Same(Identify(boot.Selected(false)), secondRef));
    assert(!PlanBoot(boot.journal.trial, secondRef, 3, BootMode::Safe).fallback.generation);

    auto history = HistoryOutcome(boot.journal, prior);
    assert(history.beforeKnown && Same(history.before, firstRef));
    history.beforeRecord = View(firstRecord);
    history.proposedRecord = View(secondRecord);
    HistoryBytes archived{};
    assert(EncodeHistory(history, archived));
    const auto entry = DecodeHistory({archived, sizeof(archived)});
    assert(entry.outcome.trial.attempt == kRuntimeCommit && Same(entry.before, firstRef));

    auto pending = prior.trial;
    assert(Stage(pending, secondRef));
    assert(!KeepRuntime(pending, TrialRef(3, "nv-drm-gpu-stats=on\n")));
    assert(!PlanBoot(pending, secondRef, kRuntimeCommit, BootMode::Normal).provisional);
}

// The admission set has no 64-flag ceiling: a registry of 130 flags works.
static void FlagSetBeyond64() {
    using Big = FlagSet<130>;
    static_assert(Big::Words == 3);
    Big a = Big::Only(0) | Big::Only(64) | Big::Only(129);
    assert(a.Test(0) && a.Test(64) && a.Test(129) && !a.Test(63) && !a.Test(128));
    assert(a.Count() == 3 && a.First() == 0);
    a.Set(130);  // out of range: ignored
    assert(a.Count() == 3 && !a.Test(130));
    a.Clear(0);
    assert(a.First() == 64);
    assert(a.Contains(Big::Only(129)) && !a.Contains(Big::Only(1)));
    assert((a & Big::Only(64)) == Big::Only(64) && !(a & Big::Only(1)));
    Big b;
    b.AtomicSet(100);
    assert(b.AtomicLoad() == Big::Only(100) && b);
    assert(!Big{} && Big{}.First() == 130);
    static_assert(AdmissionMask::Words == (kFlagCount + 63) / 64);
}

// /etc/nv-glass-extra-scanout-trial admits only nv-glass-extra-scanout=on as an image
// default; absent marker leaves every flag and arm unchanged; bad bytes are ignored.
void ExtraScanoutTrialMarker()
{
    assert(UnitMarkerBytes("1\n", 2));
    assert(!UnitMarkerBytes("0\n", 2) && !UnitMarkerBytes("1", 1) && !UnitMarkerBytes("1\n\n", 3));
    assert(!UnitMarkerBytes("1\r", 2) && !UnitMarkerBytes("on", 2) && !UnitMarkerBytes("", 0));
    assert(!UnitMarkerBytes("1\n", uint64_t(-1)));
    const auto extra = Index(kExtraScanoutTrialFlag);
    assert(kFlags[extra].phase == Phase::Boot && kFlags[extra].platform == Platform::Nvidia);
    constexpr Trial2cPreset presets[] = {Trial2cPreset::None, Trial2cPreset::All, Trial2cPreset::AttendedFour,
                                         Trial2cPreset::WithoutScheduler, Trial2cPreset::WithoutGlass,
                                         Trial2cPreset::WithoutDrm};
    for (const auto preset : presets) {
        for (unsigned i = 0; i < kFlagCount; ++i) {
            const auto& flag = kFlags[i];
            for (const auto phase : {Phase::Boot, Phase::Runtime})
                for (const auto platform : {Platform::Nvidia, Platform::Intel, Platform::Any}) {
                    const auto base = Trial2cImageDefault(flag.name, platform, phase, preset);
                    const auto absent = Trial2cImageDefault(flag.name, platform, phase, preset, false);
                    const auto marked = Trial2cImageDefault(flag.name, platform, phase, preset, true);
                    assert(bool(base.data) == bool(absent.data) && (!base.data || Matches(base, absent)));
                    if (i == extra && phase == Phase::Boot && platform == Platform::Nvidia)
                        assert(Matches(marked, "on"));
                    else if (i == extra)
                        assert(!marked.data);
                    else
                        assert(bool(base.data) == bool(marked.data) && (!base.data || Matches(base, marked)));
                }
        }
    }
    const Config empty{};
    assert(!Trial2cBootValue(empty, kExtraScanoutTrialFlag, Platform::Nvidia, Phase::Boot,
                             Trial2cPreset::AttendedFour, false).data);
    assert(Matches(Trial2cBootValue(empty, kExtraScanoutTrialFlag, Platform::Nvidia, Phase::Boot,
                                    Trial2cPreset::AttendedFour, false, true), "on"));
    assert(Matches(Trial2cBootValue(empty, kExtraScanoutTrialFlag, Platform::Nvidia, Phase::Boot,
                                    Trial2cPreset::None, false, true), "on"));
    assert(!Trial2cBootValue(empty, kExtraScanoutTrialFlag, Platform::Nvidia, Phase::Boot,
                             Trial2cPreset::AttendedFour, true, true).data);
    assert(!Trial2cBootValue(empty, kExtraScanoutTrialFlag, Platform::Intel, Phase::Boot,
                             Trial2cPreset::None, false, true).data);
    Config journalOff{};
    const auto record = Sign(43, "nv-glass-extra-scanout=off\n");
    assert(ParseRecord(View(record), esp, Check, signer, journalOff) == Error::None);
    assert(Matches(Trial2cBootValue(journalOff, kExtraScanoutTrialFlag, Platform::Nvidia, Phase::Boot,
                                    Trial2cPreset::AttendedFour, false, true), "off"));
    assert(!Trial2cBootValue(empty, "nv-glass-fullscreen-copy", Platform::Nvidia, Phase::Boot,
                             Trial2cPreset::AttendedFour, false, true).data);
    assert(Matches(Trial2cBootValue(empty, "nv-drm-pages", Platform::Nvidia, Phase::Boot,
                                    Trial2cPreset::AttendedFour, false, true), "2m"));
}

void DirectScanoutTrialMarker()
{
    brook::BootProtocol boot{};
    assert(!Trial2cManagedRootScope(nullptr) && !Trial2cManagedRootScope(&boot));
    boot.version = 5;
    boot.extensions = brook::BootExtensionTimingMagic;
    boot.bootStick.volumeValid = 1;
    for (unsigned trial : {BROOK_STICK_TRIAL_STARTED, BROOK_STICK_TRIAL_NONE}) {
        boot.bootStick.trial = trial;
        boot.timing.flags = brook::BootTimingBootStick;
        for (uint32_t set : {uint32_t(BROOK_STICK_ROOT), BROOK_STICK_PREV | BROOK_STICK_MANAGED, 4u}) {
            boot.bootStick.set = set;
            assert(!Trial2cManagedRootScope(&boot));
        }
        boot.bootStick.set = BROOK_STICK_ROOT | BROOK_STICK_MANAGED;
        assert(Trial2cManagedRootScope(&boot));
        for (uint32_t route : {brook::BootTimingCatalog, brook::BootTimingRecovery,
                               brook::BootTimingGuardSlot, brook::BootTimingGuardEmergency}) {
            boot.timing.flags = brook::BootTimingBootStick | route;
            assert(!Trial2cManagedRootScope(&boot));
        }
    }
    boot.timing.flags = brook::BootTimingBootStick;
    boot.bootStick.volumeValid = 0;
    assert(!Trial2cManagedRootScope(&boot));
    boot.bootStick.volumeValid = 1;
    for (unsigned trial : {BROOK_STICK_TRIAL_UNCONFIRMED, BROOK_STICK_TRIAL_MARK_FAILED}) {
        boot.bootStick.trial = trial;
        assert(!Trial2cManagedRootScope(&boot));
    }

    const auto direct = Index(kDirectScanoutTrialFlag);
    assert(!strcmp(kFlags[direct].currentDefault, "off"));
    const auto attended = Trial2cPreset::AttendedFour;
    const Config empty{};
    assert(!DirectScanoutTrialEligible(empty, attended, true, true, true, true));
    assert(!DirectScanoutTrialEligible(empty, attended, false, false, true, true));
    assert(!DirectScanoutTrialEligible(empty, attended, false, true, false, true));
    assert(!DirectScanoutTrialEligible(empty, attended, false, true, true, UnitMarkerBytes("1\nX", 3)));
    for (char marker : {'?', '1', '4', 'a', 'b', 'c'}) {
        const auto preset = DecodeTrial2cPreset(marker);
        assert(DirectScanoutTrialEligible(empty, preset, false, true, true, UnitMarkerBytes("1\n", 2)) ==
               (preset == attended));
        for (const auto& flag : kFlags)
            for (auto phase : {Phase::Boot, Phase::Runtime})
                for (auto platform : {Platform::Nvidia, Platform::Intel, Platform::Any}) {
                    const auto base = Trial2cImageDefault(flag.name, platform, phase, preset, true);
                    const auto marked = Trial2cImageDefault(flag.name, platform, phase, preset, true, true);
                    if (&flag == &kFlags[direct] && preset == attended && phase == Phase::Boot &&
                        platform == Platform::Nvidia)
                        assert(!base.data && Matches(marked, "on"));
                    else
                        assert(bool(base.data) == bool(marked.data) && (!base.data || Matches(base, marked)));
                }
    }
    Config extraOff{}, directOff{};
    const auto first = Sign(44, "nv-glass-extra-scanout=off\n");
    const auto second = Sign(45, "nv-glass-direct-scanout=off\n");
    assert(ParseRecord(View(first), esp, Check, signer, extraOff) == Error::None);
    assert(ParseRecord(View(second), esp, Check, signer, directOff) == Error::None);
    const auto value = [&](const Config& config, bool safe) {
        const bool eligible = DirectScanoutTrialEligible(config, attended, safe, true, true, true);
        return Trial2cBootValue(config, kDirectScanoutTrialFlag, Platform::Nvidia, Phase::Boot,
                                attended, safe, true, eligible);
    };
    assert(Matches(value(empty, false), "on"));
    assert(!value(extraOff, false).data && !value(empty, true).data);
    assert(Matches(value(directOff, false), "off") && !value(directOff, true).data);
}

int main() {
    FlagSetBeyond64();
    uint8_t seed[32]{};
    seed[0] = 7;
    crypto_ed25519_key_pair(secret, signer, seed);
    Trial2cDefaults();
    ExtraScanoutTrialMarker();
    DirectScanoutTrialMarker();
    Defaults();
    assert(ResolveBootSwitch({}, false) == false);
    assert(ResolveBootSwitch({}, true) == true);
    assert(ResolveBootSwitch({"off", 3}, true) == false);
    assert(ResolveBootSwitch({"on", 2}, false) == true);
    using brook::FeatureConfirmationAcceptsKey;
    assert(FeatureConfirmationAcceptsKey(true, true, 13, 12, 35, 34));
    assert(!FeatureConfirmationAcceptsKey(false, true, 13, 12, 35, 34));
    assert(!FeatureConfirmationAcceptsKey(true, false, 13, 12, 35, 34));
    assert(!FeatureConfirmationAcceptsKey(true, true, 12, 12, 35, 34));
    assert(!FeatureConfirmationAcceptsKey(true, true, 13, 12, 35, 35));
    assert(!FeatureConfirmationAcceptsKey(true, true, 13, 12, 0, 34));
    for (const auto& flag : kFlags) {
        assert(Supports(flag, true, true));
        assert(Supports(flag, false, false) == (flag.platform == Platform::Any));
        assert((flag.application == ApplyKind::Live) == (flag.control != LiveControl::None));
        assert((flag.application == ApplyKind::Restart) == bool(flag.process));
    }
    const auto& bar = kFlags[Index("nv-drm-bar1-mode")];
    const Text generic{Default(bar, false), Length(Default(bar, false))};
    const Text rtx{Default(bar, true), Length(Default(bar, true))};
    assert(!DifferentFromImageDefault(generic, generic));
    assert(!DifferentFromImageDefault(rtx, rtx));
    assert(DifferentFromImageDefault(generic, rtx));
    assert(DifferentFromImageDefault(rtx, generic));
    assert(!DifferentFromImageDefault(rtx, {}));
    assert(DifferentFromImageDefault({"", 0}, rtx));
    Decode();
    BootConsumerValues();
    TrialAdmission();
    LocalAndRemoteLanes();
    Recovery();
    ProvisionalBoot();
    TornTrialJournal();
    JournalCommit();
    GuardedGlassCommit();
    BootHandoff();
    FeatureRecordCompatibility();
    DurableHistory();
    DurableGlassIdentity();
    DurableRuntimeCommit();
    SignedFeatureRouting();
    LegacyAuxJournalMigration();
}
