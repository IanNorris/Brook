#include "../../kernel/src/dell_update_command.h"

#include <cassert>
#include <cstring>
#include <string>

using namespace brook;

static void TestDellCommands()
{
    constexpr char epoch[] = "11111111111111111111111111111111";
    const std::string prefix = std::string("@100 bridge guard ") + epoch + " bridge hardware ";
    const std::string job(32, 'a'), transaction(32, 'b'), manifest(64, 'c'), file(32, 'd');
    const auto parse = [&](const std::string& body) {
        const auto form = prefix + body + "\n";
        return ParseDellUpdateCommand(form.data(), form.size(), 1, epoch);
    };
    assert(parse("dell-update status").command == DellUpdateCommand::Status);
    const auto start = parse("dell-update start " + job + " " + transaction);
    assert(start.command == DellUpdateCommand::Start && start.operation == DellReceiverOperation::Update &&
           start.tokenBytes == 3 && start.transaction[0] == 0xbb && start.job == job);
    const auto confirm = parse("dell-update confirm B 174 " + manifest);
    assert(confirm.command == DellUpdateCommand::Confirm && confirm.confirm.slot == 1 &&
           confirm.confirm.generation == 174 && confirm.confirm.selectorDigest[0] == 0xcc);
    const auto bulk = parse("dell-bulk get " + job + " " + transaction + " " + file);
    assert(bulk.command == DellUpdateCommand::Start && bulk.operation == DellReceiverOperation::BulkGet &&
           bulk.bulkId[0] == 0xdd);
    assert(parse("dell-bulk frame " + job + " " + transaction).operation == DellReceiverOperation::BulkFrame);
    assert(parse("dell-bulk put " + job + " " + transaction).command == DellUpdateCommand::Refuse);
    assert(parse("dell-update status aliased").command == DellUpdateCommand::Refuse);
    assert(parse("dell-update confirm Recovery 174 " + manifest).command == DellUpdateCommand::Refuse);
    assert(parse("dell-update confirm A 0 " + manifest).command == DellUpdateCommand::Refuse);
    assert(parse("dell-update confirm A 18446744073709551616 " + manifest).command == DellUpdateCommand::Refuse);
    assert(parse("dell-update confirm A 174 " + std::string(64, '0')).command == DellUpdateCommand::Refuse);
    const auto stale = prefix + "dell-update status\n";
    assert(ParseDellUpdateCommand(stale.data(), stale.size(), 1,
        "22222222222222222222222222222222").command == DellUpdateCommand::Refuse);
    assert(ParseDellUpdateCommand(stale.data(), stale.size() - 1, 1, epoch).command == DellUpdateCommand::Other);
    assert(ParseDellUpdateCommand(stale.data(), stale.size(), 0, epoch).command == DellUpdateCommand::Other);
}

int main()
{
    TestDellCommands();
    const auto update = DellReceiverTargetFor(DellReceiverOperation::Update);
    const auto get = DellReceiverTargetFor(DellReceiverOperation::BulkGet);
    const auto frame = DellReceiverTargetFor(DellReceiverOperation::BulkFrame);
    assert(!std::strcmp(update.path, "/boot/HWDELLUP.ELF"));
    assert(!std::strcmp(get.path, "/boot/HWBULK.ELF") && !std::strcmp(get.path, frame.path));
    assert(update.protocol == BrookBridgeV3Update && update.operation == 3 && update.pin == 0);
    assert(get.protocol == BrookBridgeV3Bulk && get.operation == 2 && get.pin == frame.pin);
    assert(frame.protocol == BrookBridgeV3Bulk && frame.operation == 4 && frame.pin == 1);
    assert(!DellReceiverTargetFor(static_cast<DellReceiverOperation>(255)).path);
    assert(DellReceiverPathMatches(update, "/boot/HWDELLUP.ELF"));
    assert(DellReceiverPathMatches(update, "/BOOT/HWDELLUP.ELF"));
    assert(DellReceiverPathMatches(get, "/BOOT/HWBULK.ELF"));
    assert(!DellReceiverPathMatches(update, "/BOOT/HWBULK.ELF"));
    assert(!DellReceiverPathMatches(update, "/BOOT/HWDELLUP.ELF.extra"));
    assert(!DellReceiverPathMatches(update, "/elsewhere/BOOT/HWDELLUP.ELF"));
    assert(!DellReceiverPathMatches(update, "/BOOT/elsewhere/HWDELLUP.ELF"));
    assert(!DellReceiverPathMatches(update, "/BOOT"));
    assert(DellReceiverMetadataValid(0, 0, 0100755, 17));
    assert(!DellReceiverMetadataValid(0, 0, 0, 17));
    assert(!DellReceiverMetadataValid(0, 0, 0100775, 17));
    assert(!DellReceiverMetadataValid(0, 0, 0100755, (4 << 20) + 1));
    assert(!DellReceiverMetadataValid(1, 0, 0100755, 17));
    assert(!DellReceiverMetadataValid(0, 1, 0100755, 17));
    assert(!DellReceiverMetadataValid(0, 0, 0040755, 17));
    assert(!DellReceiverMetadataValid(0, 0, 0100755, 0));

    const uint8_t helper[] = {'E', 'L', 'F', 'X'}, changed[] = {'E', 'L', 'F', 'Y'};
    DellReceiverPin pin{};
    pin.size = sizeof(helper);
    BrookUpdateHash(helper, sizeof(helper), pin.sha);
    uint8_t opened[32];
    BrookUpdateHash(changed, sizeof(changed), opened);
    assert(!pin.Matches(opened, sizeof(changed)));
    BrookUpdateHash(helper, sizeof(helper), opened);
    assert(!pin.Matches(opened, sizeof(helper) - 1));
    assert(pin.Matches(opened, sizeof(helper)));

    const DellReceiverProcess admitted{10, 13, 71, 71, true};
    const DellReceiverProcess inheritedFork{11, 13, 72, 72, true};
    const DellReceiverProcess recycledPid{12, 13, 71, 71, true};
    const DellReceiverProcess inheritedThread{10, 13, 75, 71, true};
    const DellReceiverProcess otherJob{10, 14, 71, 71, true};
    const DellReceiverProcess unprivileged{10, 13, 71, 71, false};
    const uint8_t identity[32]{1}, boot[16]{2}, tx[16]{3}, zero[16]{};
    const auto operatorSuite = BrookBridgeV3OperatorSuite;
    DellReceiverCommandAdmission command{7, 1, {2}, {1}};
    assert(command.BoundTo(boot));
    command.operation = 0;
    assert(!command.BoundTo(boot)); // An authenticated discovery cannot launch a receiver.
    command.operation = 1;
    command.boot[0] = 0;
    assert(!command.BoundTo(boot));
    assert(!command.BoundTo(zero));
    command.boot[0] = 3;
    assert(!command.BoundTo(boot));
    DellReceiverLease lease;
    assert(!lease.Owns(admitted) && !lease.Claim(BrookBridgeV3Update));
    assert(!lease.Prepare(update, admitted, false, operatorSuite, false, 7, 10, identity, boot, tx));
    assert(!lease.Prepare(update, admitted, true, operatorSuite, true, 7, 10, identity, boot, tx));
    assert(!lease.Prepare(update, admitted, true, BrookBridgeV3DeviceIdentitySuite, false, 7, 10, identity, boot, tx));
    assert(!lease.Prepare(update, admitted, true, 0, false, 7, 10, identity, boot, tx));
    assert(!lease.Prepare(update, admitted, true, operatorSuite, false, 7, 10, identity, boot, zero));
    assert(!lease.Prepare(update, inheritedThread, true, operatorSuite, false, 7, 10, identity, boot, tx));
    assert(!lease.Prepare(update, unprivileged, true, operatorSuite, false, 7, 10, identity, boot, tx));
    assert(lease.Prepare(update, admitted, true, operatorSuite, false, 7, 10, identity, boot, tx));
    assert(lease.Current(admitted, 7, 10, operatorSuite, false));
    assert(!lease.Current(inheritedFork, 7, 10, operatorSuite, false));
    assert(!lease.Current(recycledPid, 7, 10, operatorSuite, false));
    assert(!lease.Current(inheritedThread, 7, 10, operatorSuite, false));
    assert(!lease.Current(otherJob, 7, 10, operatorSuite, false));
    assert(!lease.Current(unprivileged, 7, 10, operatorSuite, false));
    assert(!lease.Current(admitted, 8, 10, operatorSuite, false));
    assert(!lease.Current(admitted, 7, 10 + DellReceiverLease::LifetimeMs, operatorSuite, false));
    assert(!lease.Current(admitted, 7, 10, BrookBridgeV3DeviceIdentitySuite, false));
    assert(!lease.Current(admitted, 7, 10, operatorSuite, true));
    assert(!lease.Claim(BrookBridgeV3Bulk) && lease.Claim(BrookBridgeV3Update));
    assert(!lease.Claim(BrookBridgeV3Update) && !lease.HoldsUpdate() && !lease.ConsumeUpdate());

    BrookBridgeV3ClientHello hello{};
    hello.protocol = BrookBridgeV3Update;
    hello.operation = 3;
    std::memcpy(hello.operator_id, identity, sizeof(identity));
    std::memcpy(hello.boot_id, boot, sizeof(boot));
    std::memcpy(hello.transaction_id, tx, sizeof(tx));
    assert(lease.MatchesHello(hello));
    hello.transaction_id[0]++;
    assert(!lease.MatchesHello(hello));
    hello.transaction_id[0]--;
    hello.boot_id[0]++;
    assert(!lease.MatchesHello(hello));
    hello.boot_id[0]--;
    hello.operator_id[0]++;
    assert(!lease.MatchesHello(hello));
    hello.operator_id[0]--;
    hello.operation = 2;
    assert(!lease.MatchesHello(hello));
    hello.operation = 3;
    assert(lease.RecordChallenge(hello));
    assert(!lease.RecordChallenge(hello) && !lease.ConsumeUpdate());
    assert(lease.BeginProof() && !lease.BeginProof() && !lease.RecordChallenge(hello));
    assert(!lease.CompleteProof(false) && !lease.CompleteProof(true) && !lease.BeginProof());
    assert(lease.RecordChallenge(hello) && lease.BeginProof() && lease.CompleteProof(true));
    assert(!lease.RecordChallenge(hello) && !lease.BeginProof());
    assert(!lease.HoldsUpdate() && !lease.ConsumeUpdate());
    const uint8_t announced[32]{4}, replaced[32]{5};
    assert(lease.RecordManifest(announced) && lease.RecordManifest(announced));
    assert(!lease.RecordManifest(replaced) && !lease.MatchesManifest(replaced));
    assert(lease.MatchesManifest(announced) && lease.ConsumeUpdate() && !lease.ConsumeUpdate());
    assert(lease.Current(admitted, 7, 11, operatorSuite, false)); // Can report a committed result.
    lease = {};
    assert(!lease.Current(admitted, 7, 11, operatorSuite, false)); // Exit or re-exec removed the owner.
    assert(lease.Prepare(frame, admitted, true, operatorSuite, false, 7, 12, identity, boot, tx));
    hello.protocol = BrookBridgeV3Bulk;
    hello.operation = 4;
    assert(lease.Claim(BrookBridgeV3Bulk) && lease.RecordChallenge(hello) &&
           lease.BeginProof() && lease.CompleteProof(true));
    assert(!lease.RecordManifest(announced) && !lease.HoldsUpdate() && !lease.ConsumeUpdate());
}
