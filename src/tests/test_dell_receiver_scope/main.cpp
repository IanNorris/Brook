#include "../../kernel/src/dell_receiver_scope.h"

#include <cassert>
#include <cstring>

using namespace brook;

int main()
{
    const auto update = DellReceiverTargetFor(DellReceiverOperation::Update);
    const auto get = DellReceiverTargetFor(DellReceiverOperation::BulkGet);
    const auto frame = DellReceiverTargetFor(DellReceiverOperation::BulkFrame);
    assert(!std::strcmp(update.path, "/boot/HWDELLUP.ELF"));
    assert(!std::strcmp(get.path, "/boot/HWBULK.ELF") && !std::strcmp(get.path, frame.path));
    assert(update.protocol == BrookBridgeV3Update && update.operation == 3 && update.pin == 0);
    assert(get.protocol == BrookBridgeV3Bulk && get.operation == 2 && get.pin == frame.pin);
    assert(frame.protocol == BrookBridgeV3Bulk && frame.operation == 4 && frame.pin == 1);
    assert(!DellReceiverTargetFor(static_cast<DellReceiverOperation>(255)).path);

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
    assert(lease.HoldsUpdate() && lease.ConsumeUpdate() && !lease.ConsumeUpdate());
    assert(lease.Current(admitted, 7, 11, operatorSuite, false)); // Can report a committed result.
    lease = {};
    assert(!lease.Current(admitted, 7, 11, operatorSuite, false)); // Exit or re-exec removed the owner.
    assert(lease.Prepare(frame, admitted, true, operatorSuite, false, 7, 12, identity, boot, tx));
    hello.protocol = BrookBridgeV3Bulk;
    hello.operation = 4;
    assert(lease.Claim(BrookBridgeV3Bulk) && lease.RecordChallenge(hello) &&
           lease.BeginProof() && lease.CompleteProof(true));
    assert(!lease.HoldsUpdate() && !lease.ConsumeUpdate());
}
