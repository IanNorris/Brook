#include <cassert>
#include <filesystem>
#include <vector>
#include "../../../tools/boot_catalog_posix.h"
#include "../../shared/update/boot_catalog_desktop_policy.h"
#include "../../shared/update/boot_catalog_approval.h"

namespace {
constexpr uint32_t platform = BROOK_BOOT_CATALOG_RTX;
const uint8_t kernel[128] = {1, 2, 3};
const uint8_t initrd[512] = {4, 5, 6};
constexpr const char* kernelName = "KERNEL.ELF";

BrookBootCatalogEntry Entry(uint64_t id, uint64_t ordinal = 0, uint64_t date = 0) {
    BrookBootCatalogEntry entry{};
    entry.id = id;
    entry.verifiedOrder = ordinal;
    entry.verifiedDate = date;
    entry.kernelBytes = sizeof(kernel);
    entry.initrdBytes = sizeof(initrd);
    BrookUpdateHash(kernel, sizeof(kernel), entry.kernelSha);
    BrookUpdateHash(initrd, sizeof(initrd), entry.initrdSha);
    snprintf(entry.name, sizeof(entry.name), "Test set %" PRIu64, id);
    strcpy(entry.tag, "fixture");
    strcpy(entry.commit, "40e3d7c6");
    entry.buildTime = 100000;
    return entry;
}

std::vector<uint8_t> Encode(const std::vector<BrookBootCatalogEntry>& entries, uint64_t generation,
                            uint64_t active, uint64_t trial, uint32_t plat = platform) {
    std::vector<uint8_t> bytes(BrookBootCatalogByteSize(entries.size()));
    BrookBootCatalogEncodeHeader(bytes.data(), generation, entries.size(), active, trial, plat);
    for (uint64_t i = 0; i < entries.size(); ++i)
        BrookBootCatalogEncodeEntry(bytes.data() + BROOK_BOOT_CATALOG_HEADER_BYTES +
                                    i * BROOK_BOOT_CATALOG_ENTRY_BYTES, &entries[i]);
    BrookBootCatalogSeal(bytes.data(), bytes.size());
    return bytes;
}

void TestCodec() {
    std::vector<BrookBootCatalogEntry> entries;
    for (uint64_t i = 1; i <= 1024; ++i) entries.push_back(Entry(i, i - 1, i == 1 ? 0 : 20000 - i));
    const auto bytes = Encode(entries, 1024, 1, 1024);
    BrookBootCatalogView view{};
    assert(BrookBootCatalogParse(bytes.data(), bytes.size(), platform, &view));
    assert(view.count == 1024 && view.active == 1 && view.trial == 1024);
    BrookBootCatalogEntry row{};
    assert(BrookBootCatalogFind(&view, 512, &row) && row.verifiedOrder == 511);
    assert(!BrookBootCatalogFind(&view, 1025, &row));
    assert(!BrookBootCatalogAt(&view, 1024, &row));
    assert(BrookBootCatalogFallback(&view, 0, 0, &row) && row.id == 1024);
    assert(BrookBootCatalogFallback(&view, row.verifiedOrder, row.id, &row) && row.id == 1023);
    assert(!BrookBootCatalogFallback(&view, 1, 2, &row));
    assert(!BrookBootCatalogByteSize(UINT64_MAX));

    BrookBootCatalogView older{};
    const auto backup = Encode(entries, 1023, 8, 0);
    assert(BrookBootCatalogParse(backup.data(), backup.size(), platform, &older));
    assert(BrookBootCatalogChoose(&view, &older) == 0);
    BrookBootCatalogView other{};
    const auto conflict = Encode(entries, 1024, 8, 0);
    assert(BrookBootCatalogParse(conflict.data(), conflict.size(), platform, &other));
    assert(BrookBootCatalogChoose(&view, &other) == -2);
    assert(!BrookBootCatalogParse(bytes.data(), bytes.size() - 1, platform, &view));
    assert(BrookBootCatalogChoose(&view, &older) == 1);
    assert(!BrookBootCatalogParse(bytes.data(), bytes.size(), BROOK_BOOT_CATALOG_DELL, &view));

    // A digest-valid but structurally invalid body still fails closed.
    const auto badTrial = Encode(entries, 1024, 8, 1024);
    assert(!BrookBootCatalogParse(badTrial.data(), badTrial.size(), platform, &view));
    entries[24].id = entries[23].id;
    const auto badDup = Encode(entries, 1024, 1, 1024);
    assert(!BrookBootCatalogParse(badDup.data(), badDup.size(), platform, &view));

    char path[BROOK_BOOT_CATALOG_PATH_BYTES];
    assert(BrookBootCatalogPath(path, 42, kernelName) && !strcmp(path, "SETS/000000000000002a/KERNEL.ELF"));
    assert(!BrookBootCatalogPath(path, 42, "../escape"));
    assert(BrookBootCatalogTicket(path, 42, 19, 0) && !strcmp(path, "SETS/000000000000002a/TRY0000000000000013.BIN"));
    assert(BrookBootCatalogTicket(path, 42, 19, 1) && !strcmp(path, "SETS/000000000000002a/TRY0000000000000013.RUN"));
}

void TestRecentUnique() {
    std::vector<BrookBootCatalogEntry> entries;
    for (unsigned i = 1; i <= 25; ++i) {
        auto entry = Entry(i, i);
        entry.kernelSha[0] = uint8_t(i);
        entries.push_back(entry);
    }
    auto reinstall = entries[11];
    reinstall.id = 26;
    entries.push_back(reinstall);
    auto changedInitrd = reinstall;
    changedInitrd.id = 27;
    changedInitrd.initrdSha[0] ^= 1;
    entries.push_back(changedInitrd);

    const auto bytes = Encode(entries, 27, 1, 0);
    BrookBootCatalogView view{};
    assert(BrookBootCatalogParse(bytes.data(), bytes.size(), platform, &view));
    BrookBootCatalogEntry recent[20]{};
    assert(BrookBootCatalogRecentUnique(&view, recent, 20) == 20);
    assert(recent[0].id == 27 && recent[1].id == 26 && recent[2].id == 25);
    assert(recent[19].id == 7);
    for (unsigned i = 0; i < 20; ++i) {
        assert(recent[i].id != 12);
        if (i) assert(recent[i].id < recent[i - 1].id);
    }
    assert(BrookBootCatalogRecentUnique(&view, nullptr, 0) == 0);
}

void TestDesktopActions() {
    using namespace brook;
    const auto bytes = Encode({Entry(1, 1, 100), Entry(2), Entry(3)}, 9, 2, 9);
    BrookBootCatalogView view{};
    assert(BrookBootCatalogParse(bytes.data(), bytes.size(), platform, &view));
    BootCatalogDesktopPlan plan{};
    auto accept = BootCatalogDesktopRequest{BootCatalogDesktopAction::Accept, 9, 2, 2, 9};
    assert(!PlanBootCatalogDesktop(view, accept, 200, plan));
    assert(plan.changed && !plan.restart && plan.revision == 10 && plan.active == 2 &&
           plan.trial == 0 && plan.acceptDate == 200);
    accept.revision = 8;
    assert(PlanBootCatalogDesktop(view, accept, 200, plan) == -116);
    accept.revision = 9;
    accept.target = 3;
    assert(PlanBootCatalogDesktop(view, accept, 200, plan) == -116);
    accept.target = 2;
    accept.runningTrial = 8;
    assert(PlanBootCatalogDesktop(view, accept, 200, plan) == -116);
    const BootCatalogDesktopRequest keepRunning{BootCatalogDesktopAction::Switch, 9, 2, 2, 9};
    assert(!PlanBootCatalogDesktop(view, keepRunning, 0, plan) && !plan.changed);
    auto select = BootCatalogDesktopRequest{BootCatalogDesktopAction::Switch, 9, 2, 1, 9};
    assert(!PlanBootCatalogDesktop(view, select, 0, plan));
    assert(plan.changed && plan.restart && plan.revision == 10 && plan.active == 1 && !plan.trial);
    select.target = 3;
    assert(!PlanBootCatalogDesktop(view, select, 0, plan));
    assert(plan.changed && plan.restart && plan.revision == 10 && plan.active == 3 && plan.trial == 10);
    const BootCatalogDesktopRequest approveTrial{BootCatalogDesktopAction::Approve, 9, 2, 2, 9};
    assert(PlanBootCatalogDesktop(view, approveTrial, 500, plan) == -116);
    const BootCatalogDesktopRequest approve{BootCatalogDesktopAction::Approve, 9, 1, 1, 0};
    assert(!PlanBootCatalogDesktop(view, approve, 500, plan) && plan.changed && !plan.restart &&
           plan.revision == 9 && plan.active == 2 && plan.trial == 9 && plan.acceptDate == 500);
}

void TestManualApproval() {
    auto older = Entry(1, 1, 10);
    auto newer = Entry(2, 2, 20);
    const auto agentOnly = Entry(3, 7, 30);
    const auto trial = Entry(4);
    uint8_t log[5 * BROOK_BOOT_APPROVAL_BYTES + 1]{};
    BrookBootApprovalEncode(log, &older, 40, platform);
    BrookBootApprovalEncode(log + BROOK_BOOT_APPROVAL_BYTES, &newer, 39, platform);
    newer.kernelSha[0] ^= 1;
    BrookBootApprovalEncode(log + 2 * BROOK_BOOT_APPROVAL_BYTES, &newer, 50, platform);
    newer.kernelSha[0] ^= 1;
    BrookBootApprovalEncode(log + 3 * BROOK_BOOT_APPROVAL_BYTES, &trial, 60, platform);
    BrookBootApprovalEncode(log + 4 * BROOK_BOOT_APPROVAL_BYTES, &agentOnly, 70, platform);
    log[5 * BROOK_BOOT_APPROVAL_BYTES - 1] ^= 1; // torn completed-length record

    auto catalog = Encode({older, newer, agentOnly, trial}, 9, 4, 9);
    BrookBootCatalogView view{};
    assert(BrookBootCatalogParse(catalog.data(), catalog.size(), platform, &view));
    assert(BrookBootApprovedDate(log, sizeof(log), &older, platform) == 40);
    assert(BrookBootApprovedDate(log, sizeof(log), &newer, platform) == 39);
    assert(!BrookBootApprovedDate(log, sizeof(log), &agentOnly, platform));
    assert(!BrookBootApprovedDate(log, sizeof(log), &trial, platform));
    assert(!BrookBootApprovedDate(log, sizeof(log), &older, BROOK_BOOT_CATALOG_DELL));

    BrookUpdateSize cursor = sizeof(log) / BROOK_BOOT_APPROVAL_BYTES;
    BrookBootCatalogEntry preferred{};
    assert(BrookBootApprovedFallback(&view, log, &cursor, &preferred) && preferred.id == 2);
    assert(BrookBootApprovedFallback(&view, log, &cursor, &preferred) && preferred.id == 1);
    assert(!BrookBootApprovedFallback(&view, log, &cursor, &preferred));
    assert(BrookBootCatalogFallback(&view, 0, 0, &preferred) && preferred.id == 3);
}

void Consume(int root, uint64_t id, uint64_t token) {
    char pending[BROOK_BOOT_CATALOG_PATH_BYTES], done[BROOK_BOOT_CATALOG_PATH_BYTES];
    assert(BrookBootCatalogTicket(pending, id, token, 0));
    assert(BrookBootCatalogTicket(done, id, token, 1));
    assert(!renameat(root, pending, root, done));
    assert(BrookBootStoreAttempted(root, id, token));
}

void TestStore() {
    const char* tmpdir = getenv("TMPDIR");
    std::string name = (tmpdir ? tmpdir : "/tmp");
    name += "/brook-catalog-XXXXXX";
    assert(mkdtemp(name.data()));
    const int root = open(name.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    assert(root >= 0);
    assert(!BrookBootStoreWriteNew(root, "LEGACY.KRN", kernel, sizeof(kernel)));
    std::vector<uint8_t> padded(1024);
    memcpy(padded.data(), initrd, sizeof(initrd));
    assert(!BrookBootStoreWriteNew(root, "LEGACY.IRD", padded.data(), padded.size()));
    const int k = openat(root, "LEGACY.KRN", O_RDONLY | O_CLOEXEC);
    const int i = openat(root, "LEGACY.IRD", O_RDONLY | O_CLOEXEC);
    assert(k >= 0 && i >= 0);
    const auto legacy = Entry(1, 8, 0);
    assert(!BrookBootStoreStageFiles(root, &legacy, k, i));
    assert(!close(k) && !close(i));
    assert(!BrookBootStoreVerifyPair(root, &legacy));
    assert(!BrookBootStoreCreate(root, platform, &legacy, 1, legacy.id));
    assert(BrookBootStoreCreate(root, platform, &legacy, 1, legacy.id) && errno == EEXIST);

    BrookBootStore store{};
    assert(!BrookBootStoreOpen(root, platform, &store));
    assert(store.view.generation == 8 && store.view.count == 1 && store.index == 0);
    assert(!BrookBootStoreAction(root, &store, legacy.id, "activate", legacy.id));
    auto trial = Entry(99);
    assert(!BrookBootStoreInstall(root, &store, &trial, kernel, initrd));
    BrookBootStoreClose(&store);
    assert(!BrookBootStoreOpen(root, platform, &store));
    assert(trial.id == 9 && store.view.active == 9 && store.view.trial == 9 && store.index == 1);
    assert(BrookBootStoreAction(root, &store, trial.id, "verify", 0) && errno == EPERM);
    assert(BrookBootStoreAction(root, &store, trial.id, "remove", legacy.id) && errno == EPERM);
    assert(BrookBootStoreAction(root, &store, legacy.id, "remove", trial.id) && errno == EPERM);
    Consume(root, trial.id, store.view.trial);
    assert(!BrookBootStoreAction(root, &store, trial.id, "verify", 0));
    BrookBootStoreClose(&store);
    assert(!BrookBootStoreOpen(root, platform, &store));
    BrookBootCatalogEntry row{};
    assert(BrookBootCatalogFind(&store.view, trial.id, &row));
    assert(row.verifiedOrder == 10 && row.verifiedDate != 0 && !store.view.trial);
    assert(!BrookBootStoreList(root, &store, trial.id, 0, store.view.generation));
    assert(BrookBootStoreList(root, &store, trial.id, 0, 9) && errno == EAGAIN);

    assert(!BrookBootStoreAction(root, &store, trial.id, "pin", legacy.id));
    BrookBootStoreClose(&store);
    assert(!BrookBootStoreOpen(root, platform, &store));
    assert(BrookBootStoreAction(root, &store, trial.id, "remove", legacy.id) && errno == EPERM);
    const int newest = store.index;
    BrookBootStoreClose(&store);
    const int torn = openat(root, BrookBootStoreFile(newest), O_WRONLY | O_TRUNC | O_CLOEXEC);
    assert(torn >= 0 && write(torn, "BRKCAT01", 8) == 8 && !fsync(torn) && !close(torn));
    assert(!BrookBootStoreOpen(root, platform, &store));
    assert(store.view.generation == 10 && store.index == 1 - newest);
    assert(!BrookBootStoreAction(root, &store, trial.id, "remove", legacy.id));
    BrookBootStoreClose(&store);

    // After physical reclaim either table still safely omits the removed ID.
    assert(!BrookBootStoreOpen(root, platform, &store));
    assert(store.view.count == 1 && store.view.active == trial.id);
    assert(!BrookBootCatalogFind(&store.view, legacy.id, &row));
    assert(BrookBootStoreVerifyPair(root, &legacy) && errno == ENOENT);
    const int index = store.index;
    BrookBootStoreClose(&store);
    assert(!unlinkat(root, BrookBootStoreFile(index), 0));
    assert(!BrookBootStoreOpen(root, platform, &store));
    assert(store.view.count == 1 && store.view.active == trial.id);
    assert(!BrookBootCatalogFind(&store.view, legacy.id, &row));
    BrookBootStoreClose(&store);
    assert(!close(root));
    std::filesystem::remove_all(name);
}
}

int main() {
    TestCodec();
    TestRecentUnique();
    TestDesktopActions();
    TestManualApproval();
    TestStore();
    puts("BOOT_CATALOG_HOST_PASS");
}
