// Boot-stick self-update core: manifest parsing, RAM verification, the
// install order with injected failures, and the loader's set choice.
#define RTX_STICK_TEST 1
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <sys/stat.h>
#include "../../../tools/rtx_stick_update.h"
#include "../../third_party/monocypher/monocypher-ed25519.h"

using Bytes = std::vector<uint8_t>;

static Bytes Elf(uint8_t tag) {
    Bytes e(4096, tag);
    memset(e.data(), 0, 120);
    const uint8_t ident[] = {0x7f, 'E', 'L', 'F', 2, 1, 1};
    memcpy(e.data(), ident, sizeof(ident));
    e[16] = 2; e[18] = 62; BrookUpdatePut32(&e[20], 1);
    BrookUpdatePut64(&e[24], 0xffffffff80001000ull); // entry
    BrookUpdatePut64(&e[32], 64);                      // phoff
    e[52] = 64; e[54] = 56; e[56] = 1;
    uint8_t* p = &e[64];
    BrookUpdatePut32(p, 1); BrookUpdatePut32(p + 4, 5);
    BrookUpdatePut64(p + 8, 0); BrookUpdatePut64(p + 16, 0xffffffff80000000ull);
    BrookUpdatePut64(p + 32, 4096); BrookUpdatePut64(p + 40, 0x10000);
    return e;
}

static Bytes Set(const Bytes& k, const Bytes& i, const char* id) {
    Bytes r(BROOK_STICK_SET_BYTES, 0);
    memcpy(r.data(), "BRKSET01", 8);
    BrookUpdatePut64(&r[8], k.size()); BrookUpdatePut64(&r[16], i.size());
    BrookUpdateHash(k.data(), k.size(), &r[24]); BrookUpdateHash(i.data(), i.size(), &r[56]);
    memcpy(&r[88], id, strlen(id));
    BrookUpdatePut32(&r[136], BrookUpdateCrc(r.data(), 136));
    return r;
}

struct FileSet {
    std::string id;
    Bytes files[RTX_FILE_COUNT];
};

static FileSet MakeSet(const char* id, uint8_t tag, uint8_t loaderTag = 1) {
    FileSet s; s.id = id;
    s.files[RTX_LOADER] = Bytes(2048, loaderTag); s.files[RTX_LOADER][0] = 'M'; s.files[RTX_LOADER][1] = 'Z';
    s.files[RTX_KERNEL] = Elf(tag);
    s.files[RTX_INITRD] = Bytes(8192, tag); s.files[RTX_INITRD][510] = 0x55; s.files[RTX_INITRD][511] = 0xaa;
    const std::string cfg = "TARGET=KERNEL\\BROOK.ELF\nSTICK_SETS=1\n";
    s.files[RTX_CFG] = Bytes(cfg.begin(), cfg.end());
    s.files[RTX_README] = Bytes(100, 'r');
    const std::string json = std::string("{\"payload_id\":\"") + id + "\"}\n";
    s.files[RTX_MANIFEST_JSON] = Bytes(json.begin(), json.end());
    s.files[RTX_SET] = Set(s.files[RTX_KERNEL], s.files[RTX_INITRD], id);
    return s;
}

static Bytes Manifest(const FileSet& s, const char* label = "BROOK_RTX") {
    Bytes m(RTX_MANIFEST_BYTES, 0);
    memcpy(m.data(), "BRKRTXM1", 8); BrookUpdatePut32(&m[8], 1); BrookUpdatePut32(&m[12], RTX_FILE_COUNT);
    memcpy(&m[16], s.id.data(), s.id.size()); memcpy(&m[64], label, strlen(label)); memcpy(&m[80], "abc", 3);
    for (unsigned i = 0; i < RTX_FILE_COUNT; ++i) {
        uint8_t* e = &m[RTX_MANIFEST_HEADER + i * RTX_MANIFEST_ENTRY];
        memcpy(e, RTX_NAMES[i], strlen(RTX_NAMES[i]));
        BrookUpdatePut64(e + 40, s.files[i].size());
        BrookUpdateHash(s.files[i].data(), s.files[i].size(), e + 48);
    }
    return m;
}

static std::string Root() {
    char tmpl[] = "/tmp/rtx-stick-XXXXXX";
    assert(mkdtemp(tmpl));
    return tmpl;
}

static void Put(const std::string& path, const Bytes& data) {
    FILE* f = fopen(path.c_str(), "wb"); assert(f);
    assert(fwrite(data.data(), 1, data.size(), f) == data.size()); fclose(f);
}

static Bytes Get(const std::string& path) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return {};
    Bytes out; int c;
    while ((c = fgetc(f)) != EOF) out.push_back(uint8_t(c));
    fclose(f);
    return out;
}

static bool Exists(const std::string& path) { struct stat st; return !stat(path.c_str(), &st); }

static void Install(const std::string& root, const FileSet& s) {
    mkdir((root + "/EFI").c_str(), 0755); mkdir((root + "/EFI/BOOT").c_str(), 0755); mkdir((root + "/KERNEL").c_str(), 0755);
    for (unsigned i = 0; i < RTX_FILE_COUNT; ++i) Put(root + "/" + RTX_NAMES[i], s.files[i]);
}

// What STICK_SETS loader code would boot (mirror of stick_sets.cpp).
static std::string LoaderChoice(const std::string& root) {
    const bool pending = Exists(root + "/TRIAL.BIN"), run = Exists(root + "/TRIAL.RUN");
    const Bytes marker = Get(root + "/TRIAL.BIN");
    const Bytes current = Get(root + "/SET.BIN");
    const bool tryRoot = !run && (!pending || (current.size() == BROOK_STICK_SET_BYTES &&
        BrookStickTrialMatches(marker.data(), marker.size(), current.data())));
    for (unsigned attempt = 0; attempt < (tryRoot ? 2u : 1u); ++attempt) {
        const bool prev = !tryRoot || attempt != 0;
        const Bytes set = Get(root + (prev ? "/PREV/SET.BIN" : "/SET.BIN"));
        const Bytes k = Get(root + (prev ? "/PREV/BROOK.ELF" : "/KERNEL/BROOK.ELF"));
        const Bytes i = Get(root + (prev ? "/PREV/INITRD.IMG" : "/INITRD.IMG"));
        if (set.size() == BROOK_STICK_SET_BYTES && !k.empty() && !i.empty() &&
            BrookStickSetMatches(set.data(), k.data(), k.size(), i.data(), i.size()))
            return std::string(prev ? "PREV:" : "root:") + BrookStickSetPayloadId(set.data());
    }
    return "none";
}

static int Apply(const std::string& root, const FileSet& s, int running, RtxReceipt* r, const char* fail = nullptr) {
    if (fail) setenv("RTX_TEST_FAIL_AT", fail, 1); else unsetenv("RTX_TEST_FAIL_AT");
    Bytes m = Manifest(s);
    RtxManifest parsed;
    assert(RtxManifestParse(m.data(), m.size(), &parsed) == RTX_OK);
    uint8_t* files[RTX_FILE_COUNT];
    Bytes copy[RTX_FILE_COUNT];
    for (unsigned i = 0; i < RTX_FILE_COUNT; ++i) { copy[i] = s.files[i]; files[i] = copy[i].data(); }
    assert(RtxContentValid(&parsed, files) == RTX_OK);
    return RtxApply(root.c_str(), &parsed, files, running, r);
}

static FileSet SlotSet(const char* id, uint8_t tag) {
    FileSet set = MakeSet(id, tag);
    const char capability[] = BROOK_STICK_SLOTS_CAPABILITY;
    for (unsigned i = 0; i < sizeof(capability); ++i) {
        set.files[RTX_LOADER][512 + 2 * i] = capability[i];
        set.files[RTX_LOADER][513 + 2 * i] = 0;
    }
    return set;
}

static void ConfirmRoot(const std::string& root) {
    RtxSlots slots;
    assert(!RtxReadSlots(root.c_str(), &slots) && slots.active >= 0);
    assert(BrookStickSlotBound(slots.journal + 120, slots.sets[0]));
    memset(slots.journal + 120, 0, 32);
    RtxRemember(slots.journal, BROOK_STICK_ROOT, slots.sets[0]);
    assert(!RtxCommitSlots(root.c_str(), &slots));
    assert(!unlink((root + "/TRIAL.BIN").c_str()));
}

static void ManagedSlots() {
    const auto a = SlotSet("slot-a", 1), b = SlotSet("slot-b", 2),
               c = SlotSet("slot-c", 3), d = SlotSet("slot-d", 4);
    const auto root = Root();
    RtxReceipt receipt{};
    const auto unmanaged = Root();
    Install(unmanaged, MakeSet("old-loader", 0));
    const auto oldLoader = Get(unmanaged + "/" + RTX_NAMES[RTX_LOADER]);
    assert(Apply(unmanaged, b, BROOK_STICK_ROOT, &receipt) == RTX_OK);
    RtxSlots slots;
    assert(!RtxReadSlots(unmanaged.c_str(), &slots) && slots.active < 0);
    assert(Get(unmanaged + "/" + RTX_NAMES[RTX_LOADER]) == oldLoader);

    Install(root, a);
    assert(!RtxReadSlots(root.c_str(), &slots) && slots.active < 0);
    assert(!RtxCommitSlots(root.c_str(), &slots));
    assert(Apply(root, b, BROOK_STICK_ROOT, &receipt, "space") == RTX_E_SPACE);
    assert(!Exists(root + "/PREV") && Get(root + "/SET.BIN") == a.files[RTX_SET]);
    assert(Apply(root, b, BROOK_STICK_ROOT, &receipt) == RTX_OK);
    ConfirmRoot(root);
    assert(!RtxReadSlots(root.c_str(), &slots));
    assert(RtxConfirmed(&slots, BROOK_STICK_ROOT) && RtxConfirmed(&slots, BROOK_STICK_PREV));
    assert(!RtxConfirmed(&slots, BROOK_STICK_PREV2));
    slots.journal[19] = BROOK_STICK_PREV;
    assert(!RtxCommitSlots(root.c_str(), &slots));
    assert(Apply(root, c, BROOK_STICK_ROOT, &receipt) == RTX_OK);
    assert(!RtxReadSlots(root.c_str(), &slots) && slots.journal[16] == BROOK_STICK_PREV2);
    assert(RtxConfirmed(&slots, BROOK_STICK_PREV2) && !RtxConfirmed(&slots, BROOK_STICK_ROOT));
    assert(Get(root + "/PREV2/SET.BIN") == b.files[RTX_SET]);
    assert(Get(root + "/PREV/SET.BIN") == a.files[RTX_SET]);
    assert(std::string(receipt.prev_payload_id) == b.id);

    // Interrupt a following update both before and after journal selection.
    assert(Apply(root, d, BROOK_STICK_PREV2, &receipt, "journal") == RTX_E_JOURNAL);
    assert(!RtxReadSlots(root.c_str(), &slots) && RtxConfirmed(&slots, BROOK_STICK_PREV2));
    assert(Apply(root, d, BROOK_STICK_PREV2, &receipt, "swap") == RTX_E_SWAP);
    assert(!RtxReadSlots(root.c_str(), &slots));
    assert(slots.journal[19] == BROOK_STICK_PREV);
    assert(!BrookStickSlotBound(slots.journal + 120, slots.sets[0]));
    assert(RtxConfirmed(&slots, BROOK_STICK_PREV) && RtxConfirmed(&slots, BROOK_STICK_PREV2));

    const auto legacy = MakeSet("legacy-update", 7);
    assert(Apply(root, legacy, BROOK_STICK_PREV2, &receipt) == RTX_E_JOURNAL);
    assert(Get(root + "/PREV/SET.BIN") == a.files[RTX_SET]);
    assert(Get(root + "/PREV2/SET.BIN") == b.files[RTX_SET]);

    // A torn newest record still leaves the old copy available.
    const auto survivor = 1 - slots.active;
    Put(root + "/" + RTX_JOURNAL_NAMES[slots.active], Bytes{0, 1});
    assert(!RtxReadSlots(root.c_str(), &slots) && slots.active == survivor);
    assert(RtxConfirmed(&slots, BROOK_STICK_PREV));
    Put(root + "/PREV/SET.BIN", b.files[RTX_SET]);
    assert(!RtxReadSlots(root.c_str(), &slots) && !RtxConfirmed(&slots, BROOK_STICK_PREV));
}

static void ReplaceRunningTrial(bool managed) {
    const auto a = SlotSet("confirmed-a", 1), b = SlotSet("trial-b", 2), c = SlotSet("trial-c", 3);
    for (const char* failure : {"stage", "swap", ""}) {
        const std::string root = Root();
        Install(root, a);
        RtxSlots slots;
        if (managed) {
            assert(!RtxReadSlots(root.c_str(), &slots));
            assert(!RtxCommitSlots(root.c_str(), &slots));
        }
        RtxReceipt receipt;
        assert(Apply(root, b, BROOK_STICK_ROOT, &receipt) == RTX_OK);
        assert(!rename((root + "/TRIAL.BIN").c_str(), (root + "/TRIAL.RUN").c_str()));
        Put(root + "/TRIAL.KPT", b.files[RTX_SET]);
        const Bytes goodSet = Get(root + "/PREV/SET.BIN");
        const Bytes goodKernel = Get(root + "/PREV/BROOK.ELF");
        const Bytes goodInitrd = Get(root + "/PREV/INITRD.IMG");
        assert(goodSet == a.files[RTX_SET]);
        const int updated = Apply(root, c, BROOK_STICK_ROOT, &receipt, *failure ? failure : nullptr);
        assert(Get(root + "/PREV/SET.BIN") == goodSet &&
               Get(root + "/PREV/BROOK.ELF") == goodKernel && Get(root + "/PREV/INITRD.IMG") == goodInitrd);
        assert(!Exists(root + "/PREV2/SET.BIN"));
        if (!strcmp(failure, "stage")) {
            assert(updated == RTX_E_STAGE && Exists(root + "/TRIAL.KPT"));
            assert(Get(root + "/SET.BIN") == b.files[RTX_SET]);
        } else if (!strcmp(failure, "swap")) {
            assert(updated == RTX_E_SWAP && !Exists(root + "/TRIAL.KPT"));
            assert(Exists(root + "/TRIAL.RUN") && !Exists(root + "/TRIAL.BIN"));
            assert(LoaderChoice(root) == "PREV:confirmed-a");
        } else {
            assert(updated == RTX_OK && std::string(receipt.prev_payload_id) == a.id);
            assert(!receipt.prev_rebuilt && !Exists(root + "/TRIAL.KPT"));
            assert(LoaderChoice(root) == "root:trial-c");
            assert(!rename((root + "/TRIAL.BIN").c_str(), (root + "/TRIAL.RUN").c_str()));
            assert(LoaderChoice(root) == "PREV:confirmed-a");
        }
        if (managed) {
            assert(!RtxReadSlots(root.c_str(), &slots));
            assert(RtxConfirmed(&slots, BROOK_STICK_PREV) && !RtxConfirmed(&slots, BROOK_STICK_ROOT));
            assert(slots.journal[16] == BROOK_STICK_PREV && !slots.journal[17]);
            if (!*failure) assert(BrookStickSlotBound(slots.journal + 120, slots.sets[0]));
        }
        if (!*failure) {
            // Stale or overlapping markers must never expose a spent root.
            Put(root + "/TRIAL.BIN", Bytes(b.id.begin(), b.id.end()));
            assert(LoaderChoice(root) == "PREV:confirmed-a");
            assert(!unlink((root + "/TRIAL.RUN").c_str()));
            assert(LoaderChoice(root) == "PREV:confirmed-a");
            Bytes paddedMarker(c.id.begin(), c.id.end());
            paddedMarker.push_back(0);
            assert(!BrookStickTrialMatches(paddedMarker.data(), paddedMarker.size(), c.files[RTX_SET].data()));
            // Refuse a replacement when the retained payload is no longer verified.
            Put(root + "/PREV/BROOK.ELF", Bytes{1});
            assert(Apply(root, b, BROOK_STICK_ROOT, &receipt) == RTX_E_PREV);
            assert(Get(root + "/SET.BIN") == c.files[RTX_SET]);
            assert(LoaderChoice(root) == "none");
        }
    }
}

static void ImportLegacyTrial() {
    const auto a = SlotSet("legacy-a", 1), b = SlotSet("legacy-b", 2);
    const auto root = Root();
    Install(root, b);
    assert(!mkdir((root + "/PREV").c_str(), 0755));
    for (unsigned i = 0; i < RTX_FILE_COUNT; ++i) Put(root + "/" + RTX_PREV_NAMES[i], a.files[i]);
    Put(root + "/TRIAL.RUN", Bytes(b.id.begin(), b.id.end()));
    RtxSlots slots;
    assert(!RtxReadSlots(root.c_str(), &slots) && slots.active < 0);
    assert(BrookStickSlotBound(slots.journal + 120, slots.sets[0]));
    assert(!RtxConfirmed(&slots, BROOK_STICK_ROOT) && RtxConfirmed(&slots, BROOK_STICK_PREV));
    slots.journal[19] = BROOK_STICK_PREV;
    assert(!RtxCommitSlots(root.c_str(), &slots));
    assert(!RtxReadSlots(root.c_str(), &slots) && slots.active >= 0);
    assert(BrookStickSlotBound(slots.journal + 120, slots.sets[0]));
}

int main() {
    const FileSet a = MakeSet("brook-rtx-smoke-aaaa", 0x11), b = MakeSet("brook-rtx-smoke-bbbb", 0x22);

    // Manifest structure, label and names.
    {
        RtxManifest m;
        Bytes good = Manifest(b);
        assert(RtxManifestParse(good.data(), good.size(), &m) == RTX_OK && m.payload_id == std::string("brook-rtx-smoke-bbbb"));
        Bytes wrong = Manifest(b, "BROOK");
        assert(RtxManifestParse(wrong.data(), wrong.size(), &m) == RTX_E_LABEL);
        Bytes renamed = good; renamed[RTX_MANIFEST_HEADER + RTX_MANIFEST_ENTRY + 1] = 'X';
        assert(RtxManifestParse(renamed.data(), renamed.size(), &m) == RTX_E_MANIFEST);
        assert(RtxManifestParse(good.data(), good.size() - 1, &m) == RTX_E_MANIFEST);
        Bytes huge = good; BrookUpdatePut64(&huge[RTX_MANIFEST_HEADER + 40], RTX_TOTAL_MAX + 1ull);
        assert(RtxManifestParse(huge.data(), huge.size(), &m) == RTX_E_MANIFEST);
    }
    // RAM verification: digests, kernel format, SET.BIN consistency, STICK_SETS.
    {
        Bytes m = Manifest(b); RtxManifest parsed; RtxManifestParse(m.data(), m.size(), &parsed);
        for (unsigned bad = 0; bad < RTX_FILE_COUNT; ++bad) {
            Bytes copy[RTX_FILE_COUNT]; uint8_t* files[RTX_FILE_COUNT];
            for (unsigned i = 0; i < RTX_FILE_COUNT; ++i) { copy[i] = b.files[i]; files[i] = copy[i].data(); }
            copy[bad][copy[bad].size() / 2] ^= 0x40;
            assert(RtxContentValid(&parsed, files) == RTX_E_HASH);
        }
        FileSet noSets = b; const std::string cfg = "TARGET=KERNEL\\BROOK.ELF\n";
        noSets.files[RTX_CFG] = Bytes(cfg.begin(), cfg.end());
        Bytes m2 = Manifest(noSets); RtxManifestParse(m2.data(), m2.size(), &parsed);
        uint8_t* files[RTX_FILE_COUNT];
        for (unsigned i = 0; i < RTX_FILE_COUNT; ++i) files[i] = noSets.files[i].data();
        assert(RtxContentValid(&parsed, files) == RTX_E_CONTENT);
        FileSet mismatch = b; mismatch.files[RTX_SET] = a.files[RTX_SET];
        Bytes m3 = Manifest(mismatch); RtxManifestParse(m3.data(), m3.size(), &parsed);
        for (unsigned i = 0; i < RTX_FILE_COUNT; ++i) files[i] = mismatch.files[i].data();
        assert(RtxContentValid(&parsed, files) == RTX_E_CONTENT);
    }
    // Signature domain: Ed25519 over domain || manifest; one flipped bit fails.
    {
        uint8_t seed[32]; for (unsigned i = 0; i < 32; ++i) seed[i] = uint8_t(i * 7 + 1);
        uint8_t secret[64], pub[32], sig[64];
        crypto_ed25519_key_pair(secret, pub, seed);
        Bytes m = Manifest(b), msg(reinterpret_cast<const uint8_t*>(RTX_SIGN_DOMAIN), reinterpret_cast<const uint8_t*>(RTX_SIGN_DOMAIN) + RTX_SIGN_DOMAIN_BYTES);
        assert(msg.size() == 28 && msg.back() == 0);
        msg.insert(msg.end(), m.begin(), m.end());
        crypto_ed25519_sign(sig, secret, msg.data(), msg.size());
        assert(!crypto_ed25519_check(sig, pub, msg.data(), msg.size()));
        msg[40] ^= 1; assert(crypto_ed25519_check(sig, pub, msg.data(), msg.size()));
    }
    // The independently signed loader is an immutable sibling of the firmware
    // default, with no root/PREV or trial side effects.
    {
        const std::string root = Root();
        Install(root, a);
        FileSet candidate = MakeSet("brook-rtx-smoke-candidate", 0x33, 2);
        const Bytes raw = Manifest(candidate);
        RtxManifest m;
        assert(RtxManifestParse(raw.data(), raw.size(), &m) == RTX_OK);
        char name[RTX_LOADER_PATH_BYTES];
        RtxLoaderCandidate(&m, name);
        const std::string path = root + "/" + name;
        assert(path != root + "/" + RTX_NAMES[RTX_LOADER]);
        Bytes corrupted = candidate.files[RTX_LOADER];
        corrupted.back() ^= 1;
        assert(RtxStageLoader(root.c_str(), &m, corrupted.data()) == RTX_E_HASH);
        for (const char* step : {"loader-stage", "loader-publish"}) {
            setenv("RTX_TEST_FAIL_AT", step, 1);
            assert(RtxStageLoader(root.c_str(), &m, candidate.files[RTX_LOADER].data()) == RTX_E_STAGE);
            assert(!Exists(path) && !Exists(path + ".TMP"));
        }
        unsetenv("RTX_TEST_FAIL_AT");
        assert(RtxStageLoader(root.c_str(), &m, candidate.files[RTX_LOADER].data()) == RTX_OK);
        assert(RtxVerifyLoader(root.c_str(), &m) == RTX_OK);
        assert(RtxStageLoader(root.c_str(), &m, candidate.files[RTX_LOADER].data()) == RTX_OK);
        Put(path, corrupted);
        assert(RtxVerifyLoader(root.c_str(), &m) == RTX_E_VERIFY);
        assert(RtxStageLoader(root.c_str(), &m, candidate.files[RTX_LOADER].data()) == RTX_E_STAGE);
        assert(Get(path) == corrupted);
        assert(!Exists(root + "/TRIAL.BIN") && !Exists(root + "/PREV"));
        for (unsigned i = 0; i < RTX_FILE_COUNT; ++i)
            assert(Get(root + "/" + RTX_NAMES[i]) == a.files[i]);
    }
    // Successful update from a root boot: PREV = old set, trial pending.
    {
        const std::string root = Root(); Install(root, a);
        assert(LoaderChoice(root) == "root:brook-rtx-smoke-aaaa");
        RtxReceipt r;
        assert(Apply(root, b, BROOK_STICK_ROOT, &r) == RTX_OK);
        assert(r.prev_rebuilt && !r.loader_updated && r.unchanged == 2 /* cfg, readme */ &&
               r.prev_payload_id == std::string("brook-rtx-smoke-aaaa"));
        assert(Get(root + "/PREV/BROOK.ELF") == a.files[RTX_KERNEL] && Get(root + "/PREV/BOOTX64.EFI") == a.files[RTX_LOADER]);
        assert(Exists(root + "/TRIAL.BIN") && !Exists(root + "/KERNEL/BROOK.ELF.new"));
        assert(LoaderChoice(root) == "root:brook-rtx-smoke-bbbb");
        RtxManifest m; Bytes raw = Manifest(b); RtxManifestParse(raw.data(), raw.size(), &m);
        assert(RtxVerifyInstalled(root.c_str(), &m) == RTX_OK);
        // Loader consumes the marker; an unconfirmed trial falls back to PREV.
        rename((root + "/TRIAL.BIN").c_str(), (root + "/TRIAL.RUN").c_str());
        assert(LoaderChoice(root) == "PREV:brook-rtx-smoke-aaaa");
        // From that PREV boot a further update keeps PREV (the good set).
        const FileSet c = MakeSet("brook-rtx-smoke-cccc", 0x33, 2);
        assert(Apply(root, c, BROOK_STICK_PREV, &r) == RTX_OK && !r.prev_rebuilt && !r.loader_updated);
        assert(Get(root + "/PREV/BROOK.ELF") == a.files[RTX_KERNEL] && !Exists(root + "/TRIAL.RUN"));
        assert(LoaderChoice(root) == "root:brook-rtx-smoke-cccc");
        assert(Get(root + "/EFI/BOOT/BOOTX64.EFI") == a.files[RTX_LOADER]);
    }
    // A raw replacement loader cannot be assumed to retain a compressed
    // fallback. Reject either running location before staging anything.
    for (int running : {BROOK_STICK_ROOT, BROOK_STICK_PREV}) {
        for (unsigned i : {RTX_KERNEL, RTX_INITRD}) {
            const std::string root = Root();
            Install(root, a);
            assert(!mkdir((root + "/PREV").c_str(), 0755));
            Bytes compressed = a.files[i];
            memcpy(compressed.data(), BROOK_BOOT_COMPRESSED_MAGIC, BROOK_BOOT_COMPRESSED_MAGIC_BYTES);
            const auto* names = running == BROOK_STICK_ROOT ? RTX_NAMES : RTX_PREV_NAMES;
            Put(root + "/" + RTX_PREV_NAMES[RTX_KERNEL], a.files[RTX_KERNEL]);
            Put(root + "/" + RTX_PREV_NAMES[RTX_INITRD], a.files[RTX_INITRD]);
            Put(root + "/" + names[i], compressed);
            Put(root + "/PREV/SET.BIN", a.files[RTX_SET]);
            RtxReceipt receipt;
            const FileSet replacement = MakeSet("brook-rtx-smoke-raw", 0x33, 2);
            assert(Apply(root, replacement, running, &receipt) == RTX_E_PREV);
            assert(strstr(receipt.failed_step, "compressed running set"));
            assert(Get(root + "/" + names[i]) == compressed);
            assert(Get(root + "/PREV/SET.BIN") == a.files[RTX_SET]);
            assert(Get(root + "/" + RTX_NAMES[RTX_LOADER]) == a.files[RTX_LOADER]);
            for (const char* name : RTX_NAMES) assert(!Exists(root + "/" + name + ".new"));
            assert(!Exists(root + "/TRIAL.BIN"));
        }
    }
    // Failures before the swap leave the root set and loader untouched.
    for (const char* step : {"stage", "prev", "trial"}) {
        const std::string root = Root(); Install(root, a);
        RtxReceipt r;
        const FileSet c = MakeSet("brook-rtx-smoke-cccc", 0x33, 2);
        assert(Apply(root, c, BROOK_STICK_ROOT, &r, step) != RTX_OK && r.failed_step[0]);
        for (unsigned i = 0; i < RTX_FILE_COUNT; ++i) assert(Get(root + "/" + RTX_NAMES[i]) == a.files[i]);
        assert(!Exists(root + "/TRIAL.BIN") && !Exists(root + "/KERNEL/BROOK.ELF.new"));
        assert(LoaderChoice(root) == "root:brook-rtx-smoke-aaaa");
    }
    // A failure in the swap (new kernel+initrd, old SET.BIN): loader boots PREV,
    // which is the running set; the old loader is still in place.
    {
        const std::string root = Root(); Install(root, a);
        RtxReceipt r;
        const FileSet c = MakeSet("brook-rtx-smoke-cccc", 0x33, 2);
        assert(Apply(root, c, BROOK_STICK_ROOT, &r, "swap") == RTX_E_SWAP);
        assert(Get(root + "/EFI/BOOT/BOOTX64.EFI") == a.files[RTX_LOADER] && Exists(root + "/TRIAL.RUN"));
        assert(!Exists(root + "/TRIAL.BIN"));
        assert(LoaderChoice(root) == "PREV:brook-rtx-smoke-aaaa");
    }
    ManagedSlots();
    ImportLegacyTrial();
    ReplaceRunningTrial(false);
    ReplaceRunningTrial(true);
    unsetenv("RTX_TEST_FAIL_AT");
    puts("RTX_STICK_UPDATE_PASS");
}
