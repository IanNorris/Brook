#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include "audio_settings.h"
using namespace brook;
#define CHECK(x) do {if(!(x)){std::fprintf(stderr,"FAIL %d: %s\n",__LINE__,#x);std::abort();}} while(0)

static bool parse(const char* text, uint32_t* control) { return AudioSettingsParse(text, std::strlen(text), control); }

static void roundTrip()
{
    char out[AudioSettingsMaxBytes];
    for (uint32_t v = 0; v <= 100; ++v)
        for (uint32_t m : {0u, uint32_t(BROOK_AUDIO_MUTED)}) {
            const size_t n = AudioSettingsFormat(v | m, out, sizeof(out));
            CHECK(n > 0 && n == std::strlen(out) && out[n - 1] == '\n');
            uint32_t back = 0;
            CHECK(AudioSettingsParse(out, n, &back) && back == (v | m));
        }
    CHECK(AudioSettingsFormat(30, out, sizeof(out)) &&
          !std::strcmp(out, "{\"version\":1,\"volume\":30,\"muted\":false}\n"));
    CHECK(AudioSettingsFormat(BROOK_AUDIO_MUTED | 4, out, sizeof(out)) &&
          !std::strcmp(out, "{\"version\":1,\"volume\":4,\"muted\":true}\n"));
    CHECK(!AudioSettingsFormat(101, out, sizeof(out)));
    CHECK(!AudioSettingsFormat(30, out, 8));        // too small: no partial output
    CHECK(!AudioSettingsFormat(30, nullptr, 64));
}

static void tolerantParse()
{
    uint32_t c = 0;
    CHECK(parse("{\"muted\":true,\"volume\":75}", &c) && c == (BROOK_AUDIO_MUTED | 75));
    CHECK(parse(" {\n  \"volume\" : 0 ,\n  \"muted\" : false ,\n \"version\":1 }\n\n", &c) && c == 0);
    CHECK(parse("{\"version\":1,\"volume\":100,\"muted\":false}", &c) && c == 100);
}

static void corrupt()
{
    const char* bad[] = {
        "", "   ", "{}", "{", "}", "null", "[]", "garbage",
        "{\"volume\":30}", "{\"muted\":false}",                       // missing keys
        "{\"volume\":101,\"muted\":false}", "{\"volume\":-1,\"muted\":false}",
        "{\"volume\":30.5,\"muted\":false}", "{\"volume\":\"30\",\"muted\":false}",
        "{\"volume\":00030,\"muted\":false}", "{\"volume\":99999,\"muted\":false}",
        "{\"volume\":30,\"muted\":1}", "{\"volume\":30,\"muted\":truex}",
        "{\"volume\":30,\"volume\":40,\"muted\":false}",                 // duplicate
        "{\"volume\":30,\"muted\":false,\"extra\":1}",                  // unknown key
        "{\"version\":2,\"volume\":30,\"muted\":false}",
        "{\"volume\":30,\"muted\":false,}", "{\"volume\":30 \"muted\":false}",
        "{\"volume\":30,\"muted\":false} trailing", "{\"volume\":30,\"muted\":false}{}",
    };
    for (const char* text : bad) {
        uint32_t c = 0xdead;
        if (parse(text, &c)) { std::fprintf(stderr, "accepted: %s\n", text); std::abort(); }
        CHECK(c == 0xdead);
    }
    // Embedded NUL and oversize input.
    const char nul[] = "{\"volume\":30\0,\"muted\":false}";
    uint32_t c = 0;
    CHECK(!AudioSettingsParse(nul, sizeof(nul) - 1, &c));
    std::string big = "{\"volume\":30,\"muted\":false}" + std::string(AudioSettingsMaxBytes, ' ');
    CHECK(!AudioSettingsParse(big.data(), big.size(), &c));
    CHECK(!AudioSettingsParse(nullptr, 4, &c));
}

static void load()
{
    AudioSettingsSource s{};
    // First boot: no file -> 30% unmuted.
    CHECK(AudioSettingsLoad(nullptr, 0, false, &s) == 30 && s == AudioSettingsSource::Missing);
    CHECK(!(AudioSettingsDefaultControl & BROOK_AUDIO_MUTED));
    const char* saved = "{\"version\":1,\"volume\":64,\"muted\":true}\n";
    CHECK(AudioSettingsLoad(saved, std::strlen(saved), true, &s) == (BROOK_AUDIO_MUTED | 64) &&
          s == AudioSettingsSource::Saved);
    // Corrupt (or truncated by a crash before the atomic rename existed) -> default.
    const char* torn = "{\"version\":1,\"vol";
    CHECK(AudioSettingsLoad(torn, std::strlen(torn), true, &s) == 30 && s == AudioSettingsSource::Corrupt);
    CHECK(AudioSettingsLoad(nullptr, 0, true, &s) == 30 && s == AudioSettingsSource::Corrupt);
}

struct FakeIo {
    std::vector<std::string> log;
    std::string temp, saved = "old", written;
    bool tempExists = false;
    int failAt = -1;  // index of the call that fails
    int step(const char* name) { log.push_back(name); return int(log.size()) - 1 == failAt ? -5 : 0; }
    int removeTemp() { log.push_back("removeTemp"); tempExists = false; temp.clear(); return 0; }
    int createTemp() { if (int e = step("create")) return e; tempExists = true; return 0; }
    int write(const char* t, size_t n) { if (int e = step("write")) return e; temp.assign(t, n); return 0; }
    int fsync() { return step("fsync"); }
    void close() { log.push_back("close"); }
    int chown() { return step("chown"); }
    int rename() { if (int e = step("rename")) return e; saved = temp; tempExists = false; return 0; }
    void syncDirectory() { log.push_back("syncdir"); }
};

static void atomicWrite()
{
    FakeIo io;
    CHECK(AudioSettingsWriteAtomically(io, BROOK_AUDIO_MUTED | 55) == 0);
    const std::vector<std::string> order = {"removeTemp", "create", "write", "fsync", "close", "chown", "rename", "syncdir"};
    CHECK(io.log == order);
    uint32_t c = 0;
    CHECK(AudioSettingsParse(io.saved.data(), io.saved.size(), &c) && c == (BROOK_AUDIO_MUTED | 55));
    // Any failure before the rename leaves the old file and removes the temporary.
    for (int fail : {1, 2, 3, 6}) {
        FakeIo f; f.failAt = fail;
        CHECK(AudioSettingsWriteAtomically(f, 40) == -5);
        CHECK(f.saved == "old" && !f.tempExists);
        CHECK(f.log.back() == (fail == 1 ? "create" : "removeTemp"));
    }
    // chown failure is not fatal (the file is still the user's choice).
    FakeIo chownFails; chownFails.failAt = 5;
    CHECK(AudioSettingsWriteAtomically(chownFails, 40) == 0 && chownFails.saved.find("\"volume\":40") != std::string::npos);
    FakeIo invalid;
    CHECK(AudioSettingsWriteAtomically(invalid, 200) == -22 && invalid.log.empty());
}

static void debounce()
{
    AudioSettingsDebounce d;
    d.Saved(30);
    uint32_t c = 0;
    d.Observe(30, 0);
    CHECK(!d.Pending() && !d.Due(10000, &c));
    // A slider drag: many changes, one save after it settles.
    uint64_t t = 1000;
    for (uint32_t v = 31; v <= 60; ++v, t += 50) { d.Observe(v, t); CHECK(!d.Due(t, &c)); }
    const uint64_t last = t - 50;
    CHECK(!d.Due(last + AudioSettingsQuietMs - 1, &c));
    CHECK(d.Due(last + AudioSettingsQuietMs, &c) && c == 60);
    d.Saved(60);
    CHECK(!d.Pending() && !d.Due(last + 100000, &c));
    // Returning to the saved value cancels the pending save.
    d.Observe(61, 50000); d.Observe(60, 50100);
    CHECK(!d.Pending());
    // A change that never settles still saves after MaxDelayMs.
    t = 100000;
    for (unsigned i = 0; i < 200; ++i, t += 100) {
        d.Observe(i & 1 ? 70 : 71, t);
        if (d.Due(t, &c)) break;
    }
    CHECK(t - 100000 >= AudioSettingsMaxDelayMs && t - 100000 <= AudioSettingsMaxDelayMs + 100);
    // Flush returns pending regardless of timing; nothing when clean.
    AudioSettingsDebounce f; f.Saved(10);
    CHECK(!f.Flush(&c));
    f.Observe(BROOK_AUDIO_MUTED | 10, 5);
    CHECK(f.Flush(&c) && c == (BROOK_AUDIO_MUTED | 10));
}

int main()
{
    roundTrip(); tolerantParse(); corrupt(); load(); atomicWrite(); debounce();
    std::puts("test_audio_settings OK");
    return 0;
}
