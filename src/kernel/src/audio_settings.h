#pragma once
#include <stddef.h>
#include <stdint.h>
#include "../../shared/brook_audio_control.h"

// Persisted master volume and mute (~/.config/brook/audio.json). Pure logic
// shared by the kernel saver and host tests; no I/O here.
//
// File format (one line, written atomically by the kernel):
//   {"version":1,"volume":30,"muted":false}
// Brook has a single master control shared by whichever output driver is
// registered (Dell HDA, QEMU HDA, USB audio), so one level is stored.
namespace brook {

// First session with no (or an unreadable) saved file: audible, moderate.
inline constexpr uint32_t AudioSettingsDefaultVolume = 30;
inline constexpr uint32_t AudioSettingsDefaultControl = AudioSettingsDefaultVolume;
inline constexpr size_t AudioSettingsMaxBytes = 256;
// Save after the level has been still for QuietMs; a continuous slider drag
// or held key still saves at least every MaxDelayMs.
inline constexpr uint64_t AudioSettingsQuietMs = 750;
inline constexpr uint64_t AudioSettingsMaxDelayMs = 5000;

namespace audio_settings_detail {
inline bool Space(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }
inline bool Match(const char* data, size_t len, size_t& i, const char* word)
{
    size_t j = i;
    for (; *word; ++word, ++j)
        if (j >= len || data[j] != *word) return false;
    i = j;
    return true;
}
}

// Strict parse of the saved object. Keys may appear in any order, each at
// most once; "volume" (integer 0..100) and "muted" (true/false) are
// required; "version", when present, must be 1. Anything else (unknown keys,
// strings, fractions, trailing text, NUL bytes) is corrupt: the caller then
// falls back to the default rather than guessing.
inline bool AudioSettingsParse(const char* data, size_t len, uint32_t* control)
{
    using namespace audio_settings_detail;
    if (!data || !control || !len || len > AudioSettingsMaxBytes) return false;
    size_t i = 0;
    auto skip = [&] { while (i < len && Space(data[i])) ++i; };
    skip();
    if (i >= len || data[i++] != '{') return false;
    bool haveVolume = false, haveMuted = false, haveVersion = false, muted = false;
    unsigned volume = 0;
    skip();
    if (i < len && data[i] == '}') return false;
    for (;;) {
        skip();
        enum { Volume, Muted, Version } key;
        if (Match(data, len, i, "\"volume\"")) key = Volume;
        else if (Match(data, len, i, "\"muted\"")) key = Muted;
        else if (Match(data, len, i, "\"version\"")) key = Version;
        else return false;
        skip();
        if (i >= len || data[i++] != ':') return false;
        skip();
        if (key == Muted) {
            if (haveMuted) return false;
            if (Match(data, len, i, "true")) muted = true;
            else if (Match(data, len, i, "false")) muted = false;
            else return false;
            haveMuted = true;
        } else {
            unsigned value = 0, digits = 0;
            while (i < len && data[i] >= '0' && data[i] <= '9' && digits < 4) {
                value = value * 10 + unsigned(data[i++] - '0');
                ++digits;
            }
            if (!digits || (i < len && data[i] >= '0' && data[i] <= '9')) return false;
            if (key == Volume) {
                if (haveVolume || value > 100) return false;
                volume = value; haveVolume = true;
            } else {
                if (haveVersion || value != 1) return false;
                haveVersion = true;
            }
        }
        skip();
        if (i >= len) return false;
        if (data[i] == ',') { ++i; continue; }
        if (data[i] != '}') return false;
        ++i;
        break;
    }
    skip();
    if (i != len || !haveVolume || !haveMuted) return false;
    *control = volume | (muted ? uint32_t(BROOK_AUDIO_MUTED) : 0u);
    return true;
}

// Load result: the saved state, or the default when the file is missing or
// corrupt. The flag tells the caller which, for logging.
enum class AudioSettingsSource : uint8_t { Saved, Missing, Corrupt };
inline uint32_t AudioSettingsLoad(const char* data, size_t len, bool present, AudioSettingsSource* source)
{
    uint32_t control = 0;
    AudioSettingsSource s = !present ? AudioSettingsSource::Missing :
        AudioSettingsParse(data, len, &control) ? AudioSettingsSource::Saved : AudioSettingsSource::Corrupt;
    if (source) *source = s;
    return s == AudioSettingsSource::Saved ? control : AudioSettingsDefaultControl;
}

// Serialize; returns the byte count (no terminator counted), 0 on overflow
// or an invalid control.
inline size_t AudioSettingsFormat(uint32_t control, char* out, size_t capacity)
{
    if (!out || !brook_audio_control_valid(control)) return 0;
    control &= 0x17fu;
    const char* head = "{\"version\":1,\"volume\":";
    const char* muted = (control & BROOK_AUDIO_MUTED) ? ",\"muted\":true}\n" : ",\"muted\":false}\n";
    char digits[4]; unsigned n = 0, v = brook_audio_volume(control);
    do { digits[n++] = char('0' + v % 10); v /= 10; } while (v);
    size_t length = 0;
    auto put = [&](char c) { if (length + 1 < capacity) out[length] = c; ++length; };
    for (const char* p = head; *p; ++p) put(*p);
    while (n) put(digits[--n]);
    for (const char* p = muted; *p; ++p) put(*p);
    if (length + 1 > capacity) return 0;
    out[length] = 0;
    return length;
}

// Atomic replace: write a fresh temporary, fsync it, hand it to the user,
// rename it over the saved file, then sync the directory (best effort). Any
// failure removes the temporary and leaves the previous file untouched.
// Io supplies: int removeTemp(); int createTemp(); int write(const char*,size_t);
// int fsync(); void close(); int chown(); int rename(); void syncDirectory().
template<class Io> int AudioSettingsWriteAtomically(Io& io, uint32_t control)
{
    char text[AudioSettingsMaxBytes];
    const size_t length = AudioSettingsFormat(control, text, sizeof(text));
    if (!length) return -22;
    (void)io.removeTemp();  // a stale temporary from an interrupted save
    int error = io.createTemp();
    if (error) return error;
    error = io.write(text, length);
    if (!error) error = io.fsync();
    io.close();
    if (!error) (void)io.chown();
    if (!error) error = io.rename();
    if (error) { (void)io.removeTemp(); return error; }
    io.syncDirectory();
    return 0;
}

// Debounce: feed the live control on every poll; Due() returns true (and the
// value to write) once the level has differed from the last saved value and
// been still for QuietMs, or has kept changing for MaxDelayMs.
class AudioSettingsDebounce {
public:
    void Saved(uint32_t control) { saved_ = control; known_ = true; pending_ = false; }
    bool Pending() const { return pending_; }
    void Observe(uint32_t control, uint64_t nowMs)
    {
        if (pending_ && control == latest_) return;
        if (known_ && control == saved_) { pending_ = false; return; }
        if (!pending_) firstMs_ = nowMs;
        pending_ = true; latest_ = control; changedMs_ = nowMs;
    }
    bool Due(uint64_t nowMs, uint32_t* control) const
    {
        if (!pending_) return false;
        if (nowMs - changedMs_ < AudioSettingsQuietMs && nowMs - firstMs_ < AudioSettingsMaxDelayMs) return false;
        if (control) *control = latest_;
        return true;
    }
    // Shutdown or explicit flush: whatever is pending, now.
    bool Flush(uint32_t* control) const
    {
        if (!pending_) return false;
        if (control) *control = latest_;
        return true;
    }
private:
    uint32_t saved_ = 0, latest_ = 0;
    uint64_t firstMs_ = 0, changedMs_ = 0;
    bool known_ = false, pending_ = false;
};

} // namespace brook
