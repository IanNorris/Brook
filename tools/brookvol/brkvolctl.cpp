// brkvolctl: host tool for BRKVOL1 volumes, built on the C reference library
// (src/shared/crypt). Complements tools/brookvol/brookvol.py (which owns the
// hybrid-KEM and signature modelling). Works on an image file or on a
// partition inside a disk image (--offset BYTES). It never talks to a TPM:
// TPM slots are enrolled on the target machine (kernel `cryptvol enroll`).
//
// Secrets never come from argv: BROOKVOL_PASSPHRASE / BROOKVOL_NEW_PASSPHRASE /
// BROOKVOL_RECOVERY, or an interactive prompt (getpass).
//
//   format  IMG [--offset B] --size-mib N [--data-offset-kib K] [--argon m,t,p] [--ext2 FILE]
//   inspect IMG [--offset B]                    (no secrets needed)
//   check   IMG [--offset B] [--recovery]
//   add-passphrase IMG [--offset B] [--recovery] [--argon m,t,p] [--label L]
//   add-recovery   IMG [--offset B] [--recovery]
//   remove-slot    IMG [--offset B] [--recovery] --slot N
//   rekey          IMG [--offset B] [--recovery] [--argon m,t,p]
//   decrypt        IMG [--offset B] [--recovery] --out FILE
//   recovery-v3                                 (v1, v2 or v3 key in, v3 on three lines out)
//   recovery-v2                                 (v1, v2 or v3 key in, v2 on three lines out)
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <memory>
#include <string>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#include "../../src/shared/crypt/brkvol.h"
#include "../../src/shared/crypt/crypt_prims.h"

namespace {

struct Args {
    std::string cmd, image, out, ext2, label;
    uint64_t offset = 0, data_bytes = 0, data_offset = BRKVOL_DEFAULT_DATA_OFFSET;
    uint32_t m = 262144, t = 3, p = 4;
    bool recovery = false;
    int slot = -1;
};

[[noreturn]] void Die(const char* what, int err = 0) {
    if (err) std::fprintf(stderr, "brkvolctl: %s: %s\n", what, brkvol_error_name(err));
    else std::fprintf(stderr, "brkvolctl: %s\n", what);
    std::exit(1);
}

constexpr uint64_t kMaxImageSize = static_cast<uint64_t>(std::numeric_limits<off_t>::max());

uint64_t CheckedImageOffset(uint64_t base, uint64_t size) {
    if (base > kMaxImageSize || size > kMaxImageSize - base)
        Die("image extent exceeds the host offset limit");
    return base + size;
}

uint64_t ParseSize(const char* text, uint64_t unit, const char* error) {
    const char* first = text + std::strspn(text, " \t\n\r\f\v");
    if (*first == '-') Die(error);
    char* end;
    errno = 0;
    const auto value = std::strtoull(first, &end, 0);
    if (end == first || *end || errno == ERANGE || value > kMaxImageSize / unit) Die(error);
    return value * unit;
}

void Rng(void*, uint8_t* out, size_t n) {
    while (n) {
        const ssize_t got = getrandom(out, n, 0);
        if (got <= 0) Die("getrandom failed");
        out += got;
        n -= size_t(got);
    }
}

void* AAlloc(void*, size_t bytes) { return std::malloc(bytes); }
void AFree(void*, void* p, size_t) { std::free(p); }

brkvol_factors Mem() {
    brkvol_factors f{};
    f.argon_alloc = AAlloc;
    f.argon_free = AFree;
    f.argon_max_kib = 4u << 20; // host cap: 4 GiB
    return f;
}

std::string Secret(const char* env, const char* prompt) {
    if (const char* v = std::getenv(env)) return v;
    const char* got = getpass(prompt);
    if (!got) Die("no input");
    return got;
}

void WipeString(std::string& s) {
    if (!s.empty()) brook_crypt_wipe(&s[0], s.size());
}

struct Image {
    int fd = -1;
    uint64_t base = 0;
    Image(const Args& a, bool write) : base(a.offset) {
        fd = open(a.image.c_str(), write ? O_RDWR : O_RDONLY);
        if (fd < 0) Die("cannot open image");
    }
    ~Image() { if (fd >= 0) close(fd); }
    off_t Position(uint64_t off, size_t n) const {
        const uint64_t pos = CheckedImageOffset(base, off);
        CheckedImageOffset(pos, n);
        return static_cast<off_t>(pos);
    }
    void Read(uint64_t off, void* buf, size_t n) const {
        if (pread(fd, buf, n, Position(off, n)) != ssize_t(n)) Die("short read");
    }
    void Write(uint64_t off, const void* buf, size_t n) const {
        if (pwrite(fd, buf, n, Position(off, n)) != ssize_t(n)) Die("short write");
    }
    void Sync() const { if (fsync(fd)) Die("fsync failed"); }
};

struct Volume {
    Image img;
    std::unique_ptr<brkvol_header> h{new brkvol_header};
    uint8_t vmk[32]{};
    int slot = -1;

    Volume(const Args& a, bool write) : img(a, write) {}
    ~Volume() {
        brook_crypt_wipe(vmk, sizeof vmk);
        brook_crypt_wipe(h.get(), sizeof *h);
    }
    void Load() {
        std::vector<uint8_t> a0(BRKVOL_COPY_BYTES), b0(BRKVOL_COPY_BYTES);
        img.Read(0, a0.data(), a0.size());
        img.Read(BRKVOL_COPY_BYTES, b0.data(), b0.size());
        int which = -1;
        const int r = brkvol_select(a0.data(), b0.data(), h.get(), &which);
        if (r) Die("no valid BRKVOL1 header", r);
        const uint64_t data_start = CheckedImageOffset(img.base, h->data_offset);
        CheckedImageOffset(data_start, h->data_bytes);
    }
    void Unlock(const Args& a) {
        brkvol_factors f = Mem();
        std::string pw;
        uint8_t rec[32];
        if (a.recovery) {
            std::string text = Secret("BROOKVOL_RECOVERY", "Recovery key: ");
            const int r = brkvol_recovery_decode(text.data(), text.size(), rec);
            WipeString(text);
            if (r) Die("recovery key", r);
            f.recovery = rec;
        } else {
            pw = Secret("BROOKVOL_PASSPHRASE", "Passphrase: ");
            f.passphrase = reinterpret_cast<const uint8_t*>(pw.data());
            f.passphrase_len = pw.size();
        }
        const int r = brkvol_unlock(h.get(), &f, vmk, &slot);
        brook_crypt_wipe(rec, sizeof rec);
        WipeString(pw);
        if (r) Die("unlock failed", r);
    }
    // Spec 4.2 commit order: seqno+1, write one copy, fsync, write the other, fsync.
    void Commit() {
        if (!brkvol_writable(h.get())) Die("header has unknown flags; refusing to write");
        h->seqno += 1;
        brkvol_seal_copy(h.get(), vmk);
        const uint64_t first = (h->seqno % 2) ? BRKVOL_COPY_BYTES : 0;
        img.Write(first, h->raw, BRKVOL_COPY_BYTES);
        img.Sync();
        img.Write(first ? 0 : BRKVOL_COPY_BYTES, h->raw, BRKVOL_COPY_BYTES);
        img.Sync();
    }
};

// The key on three lines of about equal group counts (stdout only).
void PrintKeyLines(const char* text) {
    char line[BRKVOL_RECOVERY_LINE];
    for (unsigned l = 0; l < 3; ++l) {
        if (brkvol_recovery_line(text, std::strlen(text), l, line) < 0) Die("recovery key layout");
        std::printf("%s\n", line);
    }
    brook_crypt_wipe(line, sizeof line);
    std::fflush(stdout);
}

void PrintRecovery(const uint8_t secret[32]) {
    char text[BRKVOL_RECOVERY_TEXT];
    brkvol_recovery_encode(secret, text);
    std::printf("Recovery key (write it down; shown once):\n");
    PrintKeyLines(text);
    brook_crypt_wipe(text, sizeof text);
}

// recovery-v3 / recovery-v2: any valid recovery key (v1, v2 or v3) -> its v3
// (current) or v2 form, printed to stdout only. The key comes from
// BROOKVOL_RECOVERY, a pipe on stdin, or a hidden prompt; never from argv,
// and it is never written to a file or log.
int RecoveryConvert(bool v3) {
    std::string text;
    if (const char* v = std::getenv("BROOKVOL_RECOVERY")) {
        text = v;
    } else if (!isatty(STDIN_FILENO)) {
        char buf[256];
        size_t n;
        while ((n = std::fread(buf, 1, sizeof buf, stdin)) > 0 && text.size() < 4096) text.append(buf, n);
        brook_crypt_wipe(buf, sizeof buf);
    } else {
        text = Secret("BROOKVOL_RECOVERY", "Recovery key (v1, v2 or v3): ");
    }
    char out[BRKVOL_RECOVERY_TEXT];
    const int r = v3 ? brkvol_recovery_present_v3(text.data(), text.size(), out)
                     : brkvol_recovery_present_v2(text.data(), text.size(), out);
    WipeString(text);
    if (r) Die("recovery key", r);
    PrintKeyLines(out);
    brook_crypt_wipe(out, sizeof out);
    return 0;
}

brkvol_slot_spec PassSpec(const Args& a, const std::string& pw) {
    brkvol_slot_spec s{};
    s.factors = BRKVOL_F_PASSPHRASE;
    s.label = a.label.empty() ? "passphrase" : a.label.c_str();
    s.passphrase = reinterpret_cast<const uint8_t*>(pw.data());
    s.passphrase_len = pw.size();
    s.argon_m_kib = a.m;
    s.argon_t = a.t;
    s.argon_p = a.p;
    return s;
}

struct Xts {
    brook_xts x;
    Xts(const uint8_t vmk[32], const brkvol_header* h, uint32_t epoch) {
        uint8_t key[64];
        if (brkvol_xts_key(vmk, h, epoch, key)) Die("xts key");
        if (!brook_xts_init(&x, key)) Die("xts key halves equal");
        brook_crypt_wipe(key, sizeof key);
    }
    ~Xts() { brook_crypt_wipe(&x, sizeof x); }
};

// Write the data area: plaintext from `source` (zeros past its end), encrypted.
void WriteData(Volume& v, int source, uint64_t source_bytes) {
    Xts x(v.vmk, v.h.get(), v.h->epoch);
    std::vector<uint8_t> buf(1u << 20);
    for (uint64_t off = 0; off < v.h->data_bytes; off += buf.size()) {
        const size_t n = size_t(std::min<uint64_t>(buf.size(), v.h->data_bytes - off));
        std::fill_n(buf.data(), n, uint8_t{0});
        if (source >= 0 && off < source_bytes) {
            const size_t want = size_t(std::min<uint64_t>(n, source_bytes - off));
            if (pread(source, buf.data(), want, off_t(off)) != ssize_t(want)) Die("short read from --ext2");
        }
        for (size_t u = 0; u < n; u += BRKVOL_UNIT)
            brook_xts_encrypt(&x.x, (off + u) / BRKVOL_UNIT, buf.data() + u, BRKVOL_UNIT);
        v.img.Write(v.h->data_offset + off, buf.data(), n);
    }
    v.img.Sync();
}

int Format(const Args& a) {
    if (!a.data_bytes) Die("--size-mib is required");
    const uint64_t data_start = CheckedImageOffset(a.offset, a.data_offset);
    const uint64_t need = CheckedImageOffset(data_start, a.data_bytes);
    int source = -1;
    uint64_t source_bytes = 0;
    if (!a.ext2.empty()) {
        struct stat st{};
        source = open(a.ext2.c_str(), O_RDONLY);
        if (source < 0 || fstat(source, &st)) Die("cannot open --ext2 image");
        source_bytes = uint64_t(st.st_size);
        if (source_bytes > a.data_bytes) Die("--ext2 image larger than the data area");
    }
    {
        const int fd = open(a.image.c_str(), O_RDWR | O_CREAT, 0600);
        struct stat st{};
        if (fd < 0 || fstat(fd, &st)) Die("cannot create image");
        if (uint64_t(st.st_size) < need && ftruncate(fd, off_t(need))) Die("cannot size image");
        close(fd);
    }
    Volume v(a, true);
    uint8_t uuid[16], rec[32];
    Rng(nullptr, uuid, 16);
    Rng(nullptr, v.vmk, 32);
    Rng(nullptr, rec, 32);
    int r = brkvol_init_header(v.h.get(), uuid, a.data_offset, a.data_bytes);
    if (r) Die("geometry", r);
    std::string pw = Secret("BROOKVOL_PASSPHRASE", "New passphrase: ");
    if (pw.empty()) Die("empty passphrase");
    brkvol_factors mem = Mem();
    brkvol_slot_spec sp = PassSpec(a, pw);
    r = brkvol_build_slot(v.h.get(), 0, v.vmk, &sp, Rng, nullptr, &mem);
    if (r) Die("passphrase slot", r);
    WipeString(pw);
    brkvol_slot_spec sr{};
    sr.factors = BRKVOL_F_RECOVERY;
    sr.label = "recovery";
    sr.recovery = rec;
    r = brkvol_build_slot(v.h.get(), 1, v.vmk, &sr, Rng, nullptr, &mem);
    if (r) Die("recovery slot", r);
    std::vector<uint8_t> zero(BRKVOL_COPY_BYTES);
    v.img.Write(0, zero.data(), zero.size());
    v.img.Write(BRKVOL_COPY_BYTES, zero.data(), zero.size());
    WriteData(v, source, source_bytes);
    if (source >= 0) close(source);
    v.Commit(); // header last: a crash before this leaves no volume, not a half one
    std::printf("formatted BRKVOL1 uuid ");
    for (uint8_t b : v.h->uuid) std::printf("%02x", b);
    std::printf(" data_offset=%llu data_bytes=%llu\n", (unsigned long long)v.h->data_offset,
                (unsigned long long)v.h->data_bytes);
    PrintRecovery(rec);
    brook_crypt_wipe(rec, sizeof rec);
    return 0;
}

const char* FactorNames(uint16_t f) {
    static char buf[64];
    buf[0] = 0;
    const char* names[] = {"passphrase", "recovery", "tpm", "hybrid-kem"};
    for (int i = 0; i < 4; ++i)
        if (f & (1u << i)) {
            if (buf[0]) std::strcat(buf, "+");
            std::strcat(buf, names[i]);
        }
    return buf;
}

int Inspect(const Args& a) {
    Volume v(a, false);
    v.Load();
    const brkvol_header* h = v.h.get();
    std::printf("BRKVOL1 v1.%u suite 1 uuid ", h->version_minor);
    for (uint8_t b : h->uuid) std::printf("%02x", b);
    std::printf("\nseqno %llu epoch %u flags 0x%x%s data_offset %llu data_bytes %llu (%llu units)\n",
                (unsigned long long)h->seqno, h->epoch, h->flags,
                (h->flags & BRKVOL_FLAG_REENCRYPT) ? " (re-encryption in progress)" : "",
                (unsigned long long)h->data_offset, (unsigned long long)h->data_bytes,
                (unsigned long long)brkvol_units(h));
    for (unsigned i = 0; i < BRKVOL_SLOT_COUNT; ++i) {
        if (!brkvol_slot_active(h, i)) continue;
        const uint8_t* s = brkvol_slot(h, i);
        char label[33]{};
        std::memcpy(label, s + BRKVOL_S_LABEL, 32);
        std::printf("  slot %u: %-22s label=\"%s\" epoch=%u", i, FactorNames(brkvol_slot_factors(h, i)), label,
                    brkvol_slot_epoch(h, i));
        const uint16_t f = brkvol_slot_factors(h, i);
        if (f & BRKVOL_F_PASSPHRASE) {
            uint32_t m, t, p;
            std::memcpy(&m, s + BRKVOL_S_ARGON, 4);
            std::memcpy(&t, s + BRKVOL_S_ARGON + 4, 4);
            std::memcpy(&p, s + BRKVOL_S_ARGON + 8, 4);
            std::printf(" argon2id m=%uKiB t=%u p=%u", m, t, p);
        }
        if (f & BRKVOL_F_TPM) {
            uint16_t bank, len;
            uint32_t mask;
            std::memcpy(&bank, s + BRKVOL_S_TPM_BANK, 2);
            std::memcpy(&mask, s + BRKVOL_S_TPM_MASK, 4);
            std::memcpy(&len, s + BRKVOL_S_TPM_LEN, 2);
            std::printf(" tpm binding=");
            for (int b = 0; b < 16; ++b) std::printf("%02x", s[BRKVOL_S_TPM_BIND + b]);
            std::printf(" bank=0x%04x pcrs=0x%06x blob=%u", bank, mask, len);
        }
        std::printf("\n");
    }
    return 0;
}

int Check(const Args& a) {
    Volume v(a, false);
    v.Load();
    v.Unlock(a);
    std::printf("unlocked via slot %d; header MAC ok\n", v.slot);
    return 0;
}

int AddPassphrase(const Args& a) {
    Volume v(a, true);
    v.Load();
    v.Unlock(a);
    const int i = brkvol_free_slot(v.h.get());
    if (i < 0) Die("no free slot", i);
    std::string pw = Secret("BROOKVOL_NEW_PASSPHRASE", "New passphrase: ");
    brkvol_factors mem = Mem();
    brkvol_slot_spec sp = PassSpec(a, pw);
    const int r = brkvol_build_slot(v.h.get(), unsigned(i), v.vmk, &sp, Rng, nullptr, &mem);
    WipeString(pw);
    if (r) Die("build slot", r);
    v.Commit();
    std::printf("added passphrase slot %d\n", i);
    return 0;
}

int AddRecovery(const Args& a) {
    Volume v(a, true);
    v.Load();
    v.Unlock(a);
    const int i = brkvol_free_slot(v.h.get());
    if (i < 0) Die("no free slot", i);
    uint8_t rec[32];
    Rng(nullptr, rec, 32);
    brkvol_slot_spec sr{};
    sr.factors = BRKVOL_F_RECOVERY;
    sr.label = a.label.empty() ? "recovery" : a.label.c_str();
    sr.recovery = rec;
    const int r = brkvol_build_slot(v.h.get(), unsigned(i), v.vmk, &sr, Rng, nullptr, nullptr);
    if (r) Die("build slot", r);
    v.Commit();
    std::printf("added recovery slot %d\n", i);
    PrintRecovery(rec);
    brook_crypt_wipe(rec, sizeof rec);
    return 0;
}

int RemoveSlot(const Args& a) {
    if (a.slot < 0) Die("--slot is required");
    Volume v(a, true);
    v.Load();
    v.Unlock(a);
    const int r = brkvol_remove_slot(v.h.get(), unsigned(a.slot));
    if (r) Die("remove slot", r);
    v.Commit();
    std::printf("removed slot %d (older header images may still hold it: use rekey to revoke)\n", a.slot);
    return 0;
}

// Full VMK rotation (spec 5.6): new epoch, every unit re-encrypted, only a new
// passphrase slot and a new recovery slot survive. Checkpoints the pointer every
// 256 units. Prototype limit (spec): no hotzone journal yet, so a crash inside a
// segment can leave up to 256 units under the new key with the pointer behind.
int Rekey(const Args& a) {
    Volume v(a, true);
    v.Load();
    if (v.h->flags & BRKVOL_FLAG_REENCRYPT) Die("re-encryption already in progress (resume not implemented)");
    v.Unlock(a);
    uint8_t old_vmk[32], new_vmk[32], rec[32];
    std::memcpy(old_vmk, v.vmk, 32);
    Rng(nullptr, new_vmk, 32);
    Rng(nullptr, rec, 32);
    std::string pw = Secret("BROOKVOL_NEW_PASSPHRASE", "New passphrase: ");
    int r = brkvol_rekey_begin(v.h.get(), old_vmk, new_vmk, Rng, nullptr);
    if (r) Die("rekey", r);
    brkvol_factors mem = Mem();
    brkvol_slot_spec sp = PassSpec(a, pw);
    r = brkvol_build_slot(v.h.get(), 0, new_vmk, &sp, Rng, nullptr, &mem);
    if (r) Die("passphrase slot", r);
    WipeString(pw);
    brkvol_slot_spec sr{};
    sr.factors = BRKVOL_F_RECOVERY;
    sr.label = "recovery";
    sr.recovery = rec;
    r = brkvol_build_slot(v.h.get(), 1, new_vmk, &sr, Rng, nullptr, &mem);
    if (r) Die("recovery slot", r);
    std::memcpy(v.vmk, new_vmk, 32);
    v.Commit();
    Xts oldx(old_vmk, v.h.get(), v.h->epoch - 1), newx(new_vmk, v.h.get(), v.h->epoch);
    uint8_t unit[BRKVOL_UNIT];
    const uint64_t units = brkvol_units(v.h.get());
    while (v.h->reencrypt_ptr < units) {
        const uint64_t u = v.h->reencrypt_ptr;
        v.img.Read(v.h->data_offset + u * BRKVOL_UNIT, unit, BRKVOL_UNIT);
        brook_xts_decrypt(&oldx.x, u, unit, BRKVOL_UNIT);
        brook_xts_encrypt(&newx.x, u, unit, BRKVOL_UNIT);
        v.img.Write(v.h->data_offset + u * BRKVOL_UNIT, unit, BRKVOL_UNIT);
        v.h->reencrypt_ptr = u + 1;
        if (v.h->reencrypt_ptr % 256 == 0) {
            v.img.Sync();
            v.Commit();
        }
    }
    v.img.Sync();
    brkvol_rekey_finish(v.h.get());
    v.Commit();
    brook_crypt_wipe(unit, sizeof unit);
    brook_crypt_wipe(old_vmk, sizeof old_vmk);
    brook_crypt_wipe(new_vmk, sizeof new_vmk);
    std::printf("rekeyed to epoch %u (%llu units); all other slots dropped\n", v.h->epoch,
                (unsigned long long)units);
    PrintRecovery(rec);
    brook_crypt_wipe(rec, sizeof rec);
    return 0;
}

int Decrypt(const Args& a) {
    if (a.out.empty()) Die("--out is required");
    Volume v(a, false);
    v.Load();
    if (v.h->flags & BRKVOL_FLAG_REENCRYPT) Die("re-encryption in progress");
    v.Unlock(a);
    const int out = open(a.out.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (out < 0) Die("cannot create --out (refusing to overwrite)");
    Xts x(v.vmk, v.h.get(), v.h->epoch);
    std::vector<uint8_t> buf(1u << 20);
    for (uint64_t off = 0; off < v.h->data_bytes; off += buf.size()) {
        const size_t n = size_t(std::min<uint64_t>(buf.size(), v.h->data_bytes - off));
        v.img.Read(v.h->data_offset + off, buf.data(), n);
        for (size_t u = 0; u < n; u += BRKVOL_UNIT)
            brook_xts_decrypt(&x.x, (off + u) / BRKVOL_UNIT, buf.data() + u, BRKVOL_UNIT);
        if (write(out, buf.data(), n) != ssize_t(n)) Die("short write");
    }
    close(out);
    return 0;
}

bool ParseArgon(const char* s, Args& a) {
    return std::sscanf(s, "%u,%u,%u", &a.m, &a.t, &a.p) == 3;
}

void Usage() {
    std::fprintf(stderr,
                 "usage: brkvolctl {format|inspect|check|add-passphrase|add-recovery|remove-slot|rekey|decrypt} IMG\n"
                 "       [--offset B] [--size-mib N] [--data-offset-kib K] [--argon m,t,p] [--ext2 FILE]\n"
                 "       [--recovery] [--slot N] [--label L] [--out FILE]\n"
                 "       brkvolctl recovery-v3   (key from BROOKVOL_RECOVERY, stdin or prompt; v3 out)\n"
                 "       brkvolctl recovery-v2   (same input; the older v2 form out)\n");
    std::exit(2);
}

} // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::string(argv[1]) == "recovery-v3") return RecoveryConvert(true);
    if (argc == 2 && std::string(argv[1]) == "recovery-v2") return RecoveryConvert(false);
    if (argc < 3) Usage();
    Args a;
    a.cmd = argv[1];
    a.image = argv[2];
    for (int i = 3; i < argc; ++i) {
        const std::string o = argv[i];
        const auto next = [&]() -> const char* {
            if (i + 1 >= argc) Usage();
            return argv[++i];
        };
        if (o == "--offset") a.offset = ParseSize(next(), 1, "invalid --offset");
        else if (o == "--size-mib") a.data_bytes = ParseSize(next(), 1u << 20, "invalid --size-mib");
        else if (o == "--data-offset-kib")
            a.data_offset = ParseSize(next(), 1u << 10, "invalid --data-offset-kib");
        else if (o == "--argon") { if (!ParseArgon(next(), a)) Usage(); }
        else if (o == "--ext2") a.ext2 = next();
        else if (o == "--out") a.out = next();
        else if (o == "--label") a.label = next();
        else if (o == "--slot") a.slot = std::atoi(next());
        else if (o == "--recovery") a.recovery = true;
        else Usage();
    }
    if (a.cmd == "format") return Format(a);
    if (a.cmd == "inspect") return Inspect(a);
    if (a.cmd == "check") return Check(a);
    if (a.cmd == "add-passphrase") return AddPassphrase(a);
    if (a.cmd == "add-recovery") return AddRecovery(a);
    if (a.cmd == "remove-slot") return RemoveSlot(a);
    if (a.cmd == "rekey") return Rekey(a);
    if (a.cmd == "decrypt") return Decrypt(a);
    Usage();
}
