#include "chrome_shell_wire.h"

#include <cassert>

using namespace brook;

int main()
{
    const auto current = ExpectedShellRegistration;
    assert(current.version == ShellServiceVersion);
    assert(current.snapshotBytes == sizeof(ShellSnapshot));
    assert(current.featureRows == features::kFlagCount);
    assert(ValidateShellRegistration(current) == ShellRegistrationMismatch::None);
    assert(ValidateShellRegistration({30, 0, 0}) == ShellRegistrationMismatch::Wire);
    assert(ValidateShellRegistration({current.version, current.snapshotBytes - 64, current.featureRows}) ==
           ShellRegistrationMismatch::Snapshot);
    assert(ValidateShellRegistration({current.version, current.snapshotBytes, current.featureRows - 1}) ==
           ShellRegistrationMismatch::Rows);
    assert(ValidateShellRegistration({current.version | (uint64_t{1} << 32),
                                       current.snapshotBytes, current.featureRows}) ==
           ShellRegistrationMismatch::Wire);
    assert(ValidateShellRegistration({current.version, current.snapshotBytes | (uint64_t{1} << 32),
                                       current.featureRows}) == ShellRegistrationMismatch::Snapshot);
    assert(ValidateShellRegistration({current.version, current.snapshotBytes,
                                       current.featureRows | (uint64_t{1} << 32)}) ==
           ShellRegistrationMismatch::Rows);
}
