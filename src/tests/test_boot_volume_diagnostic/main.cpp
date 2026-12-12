// Host test for the loader TPM diagnostic text (boot_volume_diagnostic.h) and
// its fit in the 256-byte LOADER.TXT record (loader_breadcrumb.h).
#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>

#include "boot_volume_diagnostic.h"
#include "loader_breadcrumb.h"

using namespace brook::bootloader;
using brook::tpm2::ResealStep;
using brook::tpm2::Result;
using brook::tpm2::Status;
namespace cc = brook::tpm2::cc;

namespace {
std::string Text(const TpmDiagnostic& d, uint32_t cap = 200)
{
    char out[200];
    const uint32_t n = FormatTpmDiagnostic(d, out, cap);
    assert(n == std::strlen(out) && n < cap);
    return out;
}
} // namespace

int main()
{
    // Only header writes and flushes may have half-landed; everything before
    // them leaves the disk untouched and the human unlock stands.
    for (const auto step : {ResealStep::Preconditions, ResealStep::Tpm, ResealStep::BuildSlot})
        assert(ResealFailedBeforeWrite(step));
    for (const auto step : {ResealStep::Complete, ResealStep::NoLocalSlot, ResealStep::OtherCopyWrite,
                            ResealStep::OtherCopyFlush, ResealStep::SelectedCopyWrite, ResealStep::SelectedCopyFlush})
        assert(!ResealFailedBeforeWrite(step));

    TpmDiagnostic d;
    assert(Text(d) == "rng=unused");

    // A TPM error on the P-256 CreatePrimary after a P-384 template refusal.
    d.resealRan = true;
    d.step = ResealStep::Tpm;
    d.volumeError = BRKVOL_E_TPM;
    d.tpm = Result{Status::Tpm, 0x2c4, cc::CreatePrimary};
    d.p384Listed = true;
    d.p384 = Result{Status::Tpm, 0x2c7, cc::CreatePrimary};
    d.entropy = EntropySource::Efi;
    assert(Text(d) == "reseal=Tpm err=-10 tpm-error/CreatePrimary rc=0x2c4 p384=0x2c7 rng=efi");

    // No entropy: EnrollSecret reports Status::Entropy on Create.
    d = {};
    d.resealRan = true;
    d.step = ResealStep::Tpm;
    d.volumeError = BRKVOL_E_TPM;
    d.tpm = Result{Status::Entropy, 0, cc::Create};
    d.p384Listed = true;
    d.entropyFailed = true;
    assert(Text(d) == "reseal=Tpm err=-10 no-entropy/Create p384=ok rng=failed");

    // Preconditions and BuildSlot carry the volume error only.
    d = {};
    d.resealRan = true;
    d.step = ResealStep::Preconditions;
    d.volumeError = BRKVOL_E_READONLY;
    d.entropy = EntropySource::RdRand;
    assert(Text(d) == "reseal=Preconditions err=-11 p384=unlisted rng=rdrand");

    // TPM-only unlock attempt (PCRs moved), then a firmware SubmitCommand
    // failure with retries, the longest realistic line.
    d = {};
    d.unlockRan = true;
    d.unlock = Result{Status::PolicyMismatch, 0, cc::PolicyGetDigest};
    d.unlockError = BRKVOL_E_NOMATCH;
    d.unlockAttempts = 1;
    d.resealRan = true;
    d.step = ResealStep::Tpm;
    d.volumeError = BRKVOL_E_TPM;
    d.tpm = Result{Status::Transport, 0, cc::StartAuthSession};
    d.p384Listed = true;
    d.p384 = Result{Status::Tpm, 0x2c7, cc::CreatePrimary};
    d.entropy = EntropySource::Efi;
    d.retries = 7;
    d.fault = TransportFault::Submit;
    d.faultCommand = cc::StartAuthSession;
    d.efiStatus = 0x8000000000000012ull;
    const std::string longest = Text(d);
    assert(longest == "unseal=pcr-policy-mismatch/PolicyGetDigest err=-3 n=1 reseal=Tpm err=-10 "
                      "transport/StartAuthSession p384=0x2c7 rng=efi retry=7 xport=submit/StartAuthSession "
                      "efi=0x8000000000000012");
    // Unknown command codes print in hex; truncation keeps a NUL.
    d.faultCommand = 0x1234;
    assert(Text(d).find("xport=submit/0x1234") != std::string::npos);
    assert(Text(d, 12).size() == 11);

    // The common failure fits LOADER.TXT whole beside a 4K GOP line.
    breadcrumb::State st;
    st.entries = 12345;
    st.stage = "volume";
    st.gop = true;
    st.gop_w = 3840;
    st.gop_h = 2160;
    st.gop_modes = 30;
    st.volume = "unlocked by recovery key; TPM-only slot not written";
    TpmDiagnostic common;
    common.resealRan = true;
    common.step = ResealStep::Tpm;
    common.volumeError = BRKVOL_E_TPM;
    common.tpm = Result{Status::Tpm, 0x2c4, cc::CreatePrimary};
    common.p384Listed = true;
    common.p384 = Result{Status::Tpm, 0x2c7, cc::CreatePrimary};
    common.entropy = EntropySource::Efi;
    common.retries = 2;
    const std::string tpm = Text(common);
    st.tpm = tpm.c_str();
    char rec[breadcrumb::kRecordBytes];
    breadcrumb::Format(st, rec);
    const std::string record(rec, sizeof(rec));
    assert(record.find("volume=unlocked by recovery key; TPM-only slot not written\ntpm=" + tpm + "\n") !=
           std::string::npos);
    assert(rec[sizeof(rec) - 1] == '\n');
    // The longest line is clipped, never overflowing the record.
    st.tpm = longest.c_str();
    breadcrumb::Format(st, rec);
    assert(rec[sizeof(rec) - 1] == '\n' && std::string(rec, sizeof(rec)).find("tpm=unseal=") != std::string::npos);

    std::printf("test_boot_volume_diagnostic: OK\n");
    return 0;
}
