// rtx_loader_promotion::Promote over a fake ESP directory. A file is its
// content digest (the adapter's Hash); `bad` marks an unreadable/non-MZ file.
#include "../../shared/update/rtx_loader_promotion.h"
#include <array>
#include <cassert>
#include <cstring>
#include <map>
#include <string>

using namespace brook::rtx_loader_promotion;
using Digest = std::array<uint8_t, 32>;

struct File { Digest digest{}; bool bad = false; };
struct FakeEsp {
    std::map<std::string, File> files;
    int flushes = 0, exchanges = 0;
    bool failCopy = false, failExchange = false;
    int Hash(const char* name, uint8_t out[32]) {
        auto it = files.find(name);
        if (it == files.end()) return Missing;
        if (it->second.bad) return Invalid;
        memcpy(out, it->second.digest.data(), 32);
        return 0;
    }
    int Copy(const char* from, const char* to, const uint8_t expected[32]) {
        auto it = files.find(from);
        if (it == files.end()) return Missing;
        if (files.count(to)) return Busy;
        if (failCopy || it->second.bad) return Io;
        files[to] = it->second;
        return memcmp(it->second.digest.data(), expected, 32) ? Mismatch : 0;
    }
    int Exchange(const char* a, const char* b) {
        if (failExchange || !files.count(a) || !files.count(b)) return Io;
        std::swap(files[a], files[b]);
        ++exchanges;
        return 0;
    }
    int Unlink(const char* name) { return files.erase(name) ? 0 : Io; }
    bool Flush() { ++flushes; return true; }
};

Digest D(uint8_t v) { Digest d{}; d.fill(v); d[31] = uint8_t(v ^ 0x5a); return d; }
std::string N(const Digest& d) { char name[NameBytes]; Name(name, d.data()); return name; }

FakeEsp Esp(const Digest& current, const Digest& candidate) {
    FakeEsp esp;
    esp.files[DefaultName] = {current};
    esp.files[N(candidate)] = {candidate};
    return esp;
}

int main() {
    const Digest unknown = D(0x31), candidate = D(0xa7), other = D(0x44);
    assert(N(candidate).size() == 69 && N(candidate)[0] == 'B' && N(candidate).substr(65) == ".EFI");

    {   // Unknown current default: backed up under its own hash, then swapped.
        auto esp = Esp(unknown, candidate);
        const auto r = Promote(esp, candidate.data());
        assert(r.error == 0 && r.previousKnown && r.backupCreated);
        assert(!memcmp(r.previous, unknown.data(), 32));
        assert(esp.files[DefaultName].digest == candidate);
        assert(esp.files.at(N(unknown)).digest == unknown);
        assert(esp.files.at(N(candidate)).digest == candidate);
        assert(!esp.files.count(TemporaryName) && esp.exchanges == 1 && esp.flushes >= 3);
    }
    {   // An identical backup already exists: reused, not rewritten.
        auto esp = Esp(unknown, candidate);
        esp.files[N(unknown)] = {unknown};
        const auto r = Promote(esp, candidate.data());
        assert(r.error == 0 && !r.backupCreated);
        assert(esp.files[DefaultName].digest == candidate && esp.files.at(N(unknown)).digest == unknown);
    }
    {   // Unreadable current default: refuse before any write.
        auto esp = Esp(unknown, candidate);
        esp.files[DefaultName].bad = true;
        const auto before = esp.files.size();
        const auto r = Promote(esp, candidate.data());
        assert(r.error == Invalid && !r.previousKnown && esp.files.size() == before && !esp.exchanges);
        esp.files.erase(DefaultName);
        assert(Promote(esp, candidate.data()).error == Missing && !esp.exchanges);
    }
    {   // Candidate hash mismatch (staged bytes are not the signed ones): refuse.
        auto esp = Esp(unknown, candidate);
        esp.files[N(candidate)] = {other};
        const auto r = Promote(esp, candidate.data());
        assert(r.error == Mismatch && r.previousKnown && !esp.exchanges);
        assert(!esp.files.count(N(unknown)) && esp.files[DefaultName].digest == unknown);
        esp.files.erase(N(candidate));   // not staged at all
        assert(Promote(esp, candidate.data()).error == Missing && !esp.exchanges);
    }
    {   // Different bytes already under the backup's content-addressed name.
        auto esp = Esp(unknown, candidate);
        esp.files[N(unknown)] = {other};
        assert(Promote(esp, candidate.data()).error == Mismatch && !esp.exchanges);
        assert(esp.files[DefaultName].digest == unknown);
    }
    {   // Candidate is already the default; a leftover temporary blocks the swap.
        auto esp = Esp(candidate, candidate);
        assert(Promote(esp, candidate.data()).error == Invalid && !esp.exchanges);
        auto busy = Esp(unknown, candidate);
        busy.files[TemporaryName] = {other};
        assert(Promote(busy, candidate.data()).error == Busy && !busy.exchanges);
        assert(busy.files[DefaultName].digest == unknown);
    }
    {   // A failed backup copy leaves no partial backup and no swap.
        auto esp = Esp(unknown, candidate);
        esp.failCopy = true;
        assert(Promote(esp, candidate.data()).error == Io && !esp.files.count(N(unknown)) && !esp.exchanges);
    }
    {   // A failed exchange leaves the backup and candidate for inspection.
        auto esp = Esp(unknown, candidate);
        esp.failExchange = true;
        assert(Promote(esp, candidate.data()).error == Io);
        assert(esp.files[DefaultName].digest == unknown && esp.files.at(N(unknown)).digest == unknown);
    }
    return 0;
}
