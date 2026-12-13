// Reseal options B and C (13 Dec): ENCBOOT line in BROOK.CFG, Authenticode
// PE hash, TCG2 event-log PCR 4 digests, PCR 4 replay and prediction.
#include "../../shared/update/boot_encryption_cfg.h"
#include "../../shared/update/pcr4_prediction.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace brook;

static std::vector<uint8_t> Sha(const std::vector<uint8_t>& data) {
    std::vector<uint8_t> out(32);
    BrookUpdateHash(data.data(), data.size(), out.data());
    return out;
}
static void Put16(std::vector<uint8_t>& v, size_t at, uint16_t x) { v[at] = uint8_t(x); v[at + 1] = uint8_t(x >> 8); }
static void Put32(std::vector<uint8_t>& v, size_t at, uint32_t x) {
    for (int i = 0; i < 4; ++i) v[at + i] = uint8_t(x >> (8 * i));
}
static void Append32(std::vector<uint8_t>& v, uint32_t x) { for (int i = 0; i < 4; ++i) v.push_back(uint8_t(x >> (8 * i))); }
static void Append16(std::vector<uint8_t>& v, uint16_t x) { v.push_back(uint8_t(x)); v.push_back(uint8_t(x >> 8)); }

static void TestCfg() {
    uint8_t proof[156];
    std::string hex;
    for (unsigned i = 0; i < 156; ++i) { char b[3]; std::snprintf(b, 3, "%02x", (i * 7 + 3) & 255); hex += b; }
    const auto find = [&](const std::string& cfg) {
        std::memset(proof, 0, sizeof proof);
        return boot_encryption::FindCfgProof(reinterpret_cast<const uint8_t*>(cfg.data()), cfg.size(), proof);
    };
    const std::string base = "TARGET=KERNEL\\BROOK.ELF\nSTICK_SETS=1\n";
    assert(!find(base));
    assert(find(base + "ENCBOOT=" + hex + "\n") && proof[0] == 3 && proof[155] == uint8_t((155 * 7 + 3) & 255));
    assert(find("ENCBOOT=" + hex));                                   // no newline, first line
    assert(find(base + "  ENCBOOT=" + hex + "  \r\n"));               // leading/trailing spaces, CRLF
    assert(!find(base + "ENCBOOT=" + hex + "\nENCBOOT=" + hex + "\n"));  // two proofs: ambiguous
    assert(!find(base + "ENCBOOT=" + hex.substr(2) + "\n"));          // short
    std::string upper = hex;
    upper[0] = 'A';
    assert(!find(base + "ENCBOOT=" + upper + "\n"));                  // lowercase only
    assert(!find(base + "XENCBOOT=" + hex + "\n") && !find(base + "ENCBOOTS=" + hex + "\n"));
    assert(!find(base + "# ENCBOOT=" + hex + "\n"));
    std::printf("cfg proof line: ok\n");
}

// A small PE32+ image: two sections stored in reverse order, trailing data,
// optionally a certificate table at the end.
struct Pe {
    std::vector<uint8_t> bytes;
    size_t checksum, certDir, headers, sectionA, sectionB, rawA, rawB, tail;
};
static Pe MakePe(bool pe32, unsigned rvaCount, size_t certBytes) {
    Pe pe{};
    auto& b = pe.bytes;
    const size_t peAt = 0x80, opt = peAt + 24;
    const size_t optBytes = (pe32 ? 96 : 112) + rvaCount * 8;
    const size_t table = opt + optBytes;
    pe.headers = 0x400;
    b.assign(pe.headers, 0);
    b[0] = 'M'; b[1] = 'Z';
    Put32(b, 0x3c, peAt);
    b[peAt] = 'P'; b[peAt + 1] = 'E';
    Put16(b, peAt + 4, 0x8664);
    Put16(b, peAt + 6, 2);
    Put16(b, peAt + 20, uint16_t(optBytes));
    Put16(b, opt, pe32 ? 0x10b : 0x20b);
    Put32(b, opt + 60, uint32_t(pe.headers));
    pe.checksum = opt + 64;
    Put32(b, pe.checksum, 0x12345678);
    Put32(b, opt + (pe32 ? 92 : 108), rvaCount);
    const size_t dirs = opt + (pe32 ? 96 : 112);
    pe.certDir = dirs + 32;
    for (size_t i = 0; i < pe.headers; ++i) if (i > table + 80 && i < pe.headers) b[i] = uint8_t(i * 13);
    // Section A at 0x600 (512 bytes), section B at 0x400 (512 bytes): table order A, B.
    pe.rawA = 0x600; pe.rawB = 0x400;
    pe.sectionA = table; pe.sectionB = table + 40;
    std::memcpy(&b[table], ".text\0\0\0", 8);
    Put32(b, table + 16, 512); Put32(b, table + 20, uint32_t(pe.rawA));
    std::memcpy(&b[table + 40], ".data\0\0\0", 8);
    Put32(b, table + 40 + 16, 512); Put32(b, table + 40 + 20, uint32_t(pe.rawB));
    b.resize(0x800);
    for (size_t i = 0x400; i < 0x800; ++i) b[i] = uint8_t(i * 31 + 7);
    pe.tail = b.size();
    for (int i = 0; i < 100; ++i) b.push_back(uint8_t(i + 1));       // trailing data
    if (rvaCount > 4 && certBytes) {
        Put32(b, pe.certDir, uint32_t(b.size()));
        Put32(b, pe.certDir + 4, uint32_t(certBytes));
        for (size_t i = 0; i < certBytes; ++i) b.push_back(0xcc);
    }
    return pe;
}
static std::vector<uint8_t> Expected(const Pe& pe, bool cert, size_t certBytes) {
    const auto& b = pe.bytes;
    std::vector<uint8_t> m(b.begin(), b.begin() + pe.checksum);
    if (cert) {
        m.insert(m.end(), b.begin() + pe.checksum + 4, b.begin() + pe.certDir);
        m.insert(m.end(), b.begin() + pe.certDir + 8, b.begin() + pe.headers);
    } else {
        m.insert(m.end(), b.begin() + pe.checksum + 4, b.begin() + pe.headers);
    }
    m.insert(m.end(), b.begin() + pe.rawB, b.begin() + pe.rawB + 512);   // ascending PointerToRawData
    m.insert(m.end(), b.begin() + pe.rawA, b.begin() + pe.rawA + 512);
    m.insert(m.end(), b.begin() + pe.tail, b.end() - certBytes);
    return Sha(m);
}
static void TestAuthenticode() {
    uint8_t got[32];
    for (const bool pe32 : {false, true}) {
        Pe plain = MakePe(pe32, 16, 0);
        assert(pcr4::Authenticode(plain.bytes.data(), plain.bytes.size(), got) == pcr4::PeError::None);
        assert(!std::memcmp(got, Expected(plain, true, 0).data(), 32));
        // CheckSum and the certificate directory entry are excluded.
        Pe changed = plain;
        Put32(changed.bytes, changed.checksum, 0xdeadbeef);
        uint8_t again[32];
        assert(pcr4::Authenticode(changed.bytes.data(), changed.bytes.size(), again) == pcr4::PeError::None);
        assert(!std::memcmp(got, again, 32));
        // A signed copy (certificate table appended, directory filled) hashes the same.
        Pe signedPe = MakePe(pe32, 16, 64);
        assert(pcr4::Authenticode(signedPe.bytes.data(), signedPe.bytes.size(), again) == pcr4::PeError::None);
        assert(!std::memcmp(again, Expected(signedPe, true, 64).data(), 32) && !std::memcmp(got, again, 32));
        // No certificate directory at all (4 entries): only the checksum is skipped.
        Pe few = MakePe(pe32, 4, 0);
        assert(pcr4::Authenticode(few.bytes.data(), few.bytes.size(), again) == pcr4::PeError::None);
        assert(!std::memcmp(again, Expected(few, false, 0).data(), 32));
        // Any section or header byte changes the hash.
        Pe edited = plain;
        edited.bytes[plain.rawA + 9] ^= 1;
        assert(pcr4::Authenticode(edited.bytes.data(), edited.bytes.size(), again) == pcr4::PeError::None);
        assert(std::memcmp(got, again, 32));
    }
    Pe pe = MakePe(false, 16, 0);
    assert(pcr4::Authenticode(pe.bytes.data(), 0x30, got) == pcr4::PeError::Short);
    pe.bytes[0] = 'X';
    assert(pcr4::Authenticode(pe.bytes.data(), pe.bytes.size(), got) == pcr4::PeError::NotMz);
    pe = MakePe(false, 16, 0);
    Put32(pe.bytes, pe.sectionA + 16, 0x100000);   // section past the end of the file
    assert(pcr4::Authenticode(pe.bytes.data(), pe.bytes.size(), got) == pcr4::PeError::Sections);
    std::printf("authenticode: ok\n");
}

// TCG2 crypto-agile log: Spec ID event (SHA-1 + SHA-256), then PCR events.
static void Event2(std::vector<uint8_t>& log, uint32_t pcr, uint32_t type, const std::vector<uint8_t>& sha256,
                   const std::string& data) {
    Append32(log, pcr); Append32(log, type); Append32(log, 2);
    Append16(log, 0x0004); for (int i = 0; i < 20; ++i) log.push_back(uint8_t(0xa0 + i));
    Append16(log, 0x000b); log.insert(log.end(), sha256.begin(), sha256.end());
    Append32(log, uint32_t(data.size())); log.insert(log.end(), data.begin(), data.end());
}
static std::vector<uint8_t> SpecLog() {
    std::vector<uint8_t> log;
    Append32(log, 0); Append32(log, pcr4::EvNoAction);
    for (int i = 0; i < 20; ++i) log.push_back(0);
    std::vector<uint8_t> spec(16);
    std::memcpy(spec.data(), "Spec ID Event03", 16);
    Append32(spec, 0); spec.push_back(0); spec.push_back(2); spec.push_back(0); spec.push_back(2);
    Append32(spec, 2);
    Append16(spec, 0x0004); Append16(spec, 20);
    Append16(spec, 0x000b); Append16(spec, 32);
    spec.push_back(0);
    Append32(log, uint32_t(spec.size()));
    log.insert(log.end(), spec.begin(), spec.end());
    return log;
}
static std::vector<uint8_t> Digest(uint8_t seed) {
    std::vector<uint8_t> d(32);
    for (unsigned i = 0; i < 32; ++i) d[i] = uint8_t(seed * 17 + i);
    return d;
}

static void TestLogAndPrediction() {
    auto log = SpecLog();
    const auto action = Digest(1), separator = Digest(2), application = Digest(3), current = application;
    Event2(log, 0, 0x8, Digest(9), "crtm");
    Event2(log, 4, 0x80000007, action, "Calling EFI Application from Boot Option");
    Event2(log, 4, pcr4::EvNoAction, Digest(8), "no action");          // never extended
    Event2(log, 4, 0x4, separator, "\0\0\0\0");
    const size_t appAt = log.size();
    Event2(log, 4, pcr4::EvBootServicesApplication, application, "device path");
    const size_t lastAt = log.size();
    Event2(log, 12, 0xd, Digest(5), "authority");
    pcr4::Event events[pcr4::MaxEvents];
    unsigned count = 0;
    assert(pcr4::ReadPcrEvents(log.data(), log.size(), 4, events, pcr4::MaxEvents, count) == pcr4::LogError::None);
    assert(count == 3 && events[2].type == pcr4::EvBootServicesApplication);
    assert(!std::memcmp(events[0].sha256, action.data(), 32) && !std::memcmp(events[2].sha256, application.data(), 32));
    // Bounded by the last entry: unused (0xff) space after it is never parsed.
    std::vector<uint8_t> padded = log;
    padded.resize(padded.size() + 4096, 0xff);
    assert(pcr4::ReadPcrEvents(padded.data(), padded.size(), 4, events, pcr4::MaxEvents, count, lastAt) ==
           pcr4::LogError::None && count == 3);
    // Stopping at the application entry still includes it.
    assert(pcr4::ReadPcrEvents(log.data(), log.size(), 4, events, pcr4::MaxEvents, count, appAt) ==
           pcr4::LogError::None && count == 3);
    // Truncations and bad Spec ID refuse.
    assert(pcr4::ReadPcrEvents(log.data(), log.size() - 3, 4, events, pcr4::MaxEvents, count) == pcr4::LogError::Truncated);
    auto bad = log;
    bad[32] = 'X';
    assert(pcr4::ReadPcrEvents(bad.data(), bad.size(), 4, events, pcr4::MaxEvents, count) == pcr4::LogError::SpecId);
    assert(pcr4::ReadPcrEvents(log.data(), log.size(), 4, events, 2, count) == pcr4::LogError::TooMany);
    assert(pcr4::ReadPcrEvents(log.data(), log.size(), 4, events, pcr4::MaxEvents, count) == pcr4::LogError::None);

    // Replay and prediction.
    uint8_t pcr[32]{};
    for (const auto& d : {action, separator, application}) pcr4::Extend(pcr, d.data());
    uint8_t replayed[32];
    pcr4::Replay(events, count, ~0u, nullptr, replayed);
    assert(!std::memcmp(replayed, pcr, 32));
    const auto candidate = Digest(4);
    uint8_t predicted[32], expect[32]{};
    for (const auto& d : {action, separator, candidate}) pcr4::Extend(expect, d.data());
    assert(pcr4::Predict(events, count, pcr, current.data(), candidate.data(), predicted) == pcr4::Prediction::Ok);
    assert(!std::memcmp(predicted, expect, 32));
    uint8_t wrong[32];
    std::memcpy(wrong, pcr, 32);
    wrong[0] ^= 1;
    assert(pcr4::Predict(events, count, wrong, current.data(), candidate.data(), predicted) ==
           pcr4::Prediction::ReplayMismatch);
    assert(pcr4::Predict(events, count, pcr, candidate.data(), candidate.data(), predicted) ==
           pcr4::Prediction::CurrentMismatch);
    assert(pcr4::Predict(events, count, pcr, current.data(), current.data(), predicted) == pcr4::Prediction::Unchanged);
    assert(pcr4::Predict(events, 0, pcr, current.data(), candidate.data(), predicted) == pcr4::Prediction::NoEvents);
    // Two boot applications (e.g. a failed boot option first): refuse.
    pcr4::Event two[4] = {events[0], events[2], events[1], events[2]};
    uint8_t pcrTwo[32];
    pcr4::Replay(two, 4, ~0u, nullptr, pcrTwo);
    assert(pcr4::Predict(two, 4, pcrTwo, current.data(), candidate.data(), predicted) ==
           pcr4::Prediction::SeveralApplications);
    pcr4::Event none[2] = {events[0], events[1]};
    uint8_t pcrNone[32];
    pcr4::Replay(none, 2, ~0u, nullptr, pcrNone);
    assert(pcr4::Predict(none, 2, pcrNone, current.data(), candidate.data(), predicted) ==
           pcr4::Prediction::NoApplication);
    std::printf("event log and prediction: ok\n");
}

int main() {
    TestCfg();
    TestAuthenticode();
    TestLogAndPrediction();
    return 0;
}
