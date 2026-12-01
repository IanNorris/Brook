#include "rtc.h"
#include "fatfs_vfs.h"
#include "memory/heap.h"
#include "serial.h"
#include "string.h"
#include "vfs.h"

namespace brook {
namespace {

int ReadBootFile(const char* path, void* buffer, size_t capacity)
{
    auto* file = VfsOpen(path);
    if (!file) return -2;
    uint64_t offset = 0;
    const int size = VfsRead(file, buffer, capacity, &offset);
    VfsClose(file);
    return size;
}

bool IsZoneName(char* name, int size)
{
    if (size < 2 || size > 96 || name[size - 1] != '\n') return false;
    bool hasComponent = false;
    for (int i = 0; i < size - 1; ++i) {
        const char c = name[i];
        if (c == '/') {
            if (!hasComponent) return false;
            hasComponent = false;
        } else {
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '-' || c == '+' || c == '_'))
                return false;
            hasComponent = true;
        }
    }
    name[size - 1] = 0;
    return hasComponent;
}

} // namespace

void RtcConfigureBootTimezone()
{
    char zone[97]{};
    const int size = ReadBootFile("/etc/timezone", zone, sizeof(zone));
    if (size == -2) return;  // Older initrds start in UTC.
    char target[128] = "/usr/share/zoneinfo/";
    char header[4]{};
    auto* schedule = static_cast<uint8_t*>(kmalloc(RtcMaxTimezoneScheduleBytes + 1));
    bool valid = IsZoneName(zone, size) && schedule;
    if (valid) {
        memcpy(target + strlen(target), zone, size);
        const int length = ReadBootFile("/etc/brook-tz-offsets", schedule, RtcMaxTimezoneScheduleBytes + 1);
        valid = ReadBootFile(target, header, sizeof(header)) == sizeof(header) &&
                memcmp(header, "TZif", sizeof(header)) == 0 &&
                length > 0 && RtcInstallTimezoneSchedule(schedule, length) &&
                FatFsInstallBootLocaltime(target) == 0;
    }
    if (schedule) kfree(schedule);
    if (!valid) {
        RtcSetTimezoneOffset(0);
        SerialPrintf("BOOT_TIMEZONE rejected boot configuration; clock using UTC\n");
        return;
    }
    SerialPrintf("BOOT_TIMEZONE zone=%s offset_seconds=%d\n", zone, RtcGetTimezoneOffset());
}

} // namespace brook
