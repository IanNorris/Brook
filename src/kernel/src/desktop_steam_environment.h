#pragma once

namespace brook {

inline constexpr char BrookDesktopSystemBus[] =
    "DBUS_SYSTEM_BUS_ADDRESS=unix:path=/run/user/brook-system-bus";

namespace steam_environment_detail {

inline const char* AfterPrefix(const char* text, const char* prefix)
{
    while (*prefix) {
        if (*text++ != *prefix++) return nullptr;
    }
    return text;
}

inline bool Matches(const char* text, const char* literal)
{
    const char* rest = AfterPrefix(text, literal);
    return rest && !*rest;
}

} // namespace steam_environment_detail

inline bool BrookSteamLaunchPath(const char* path)
{
    using namespace steam_environment_detail;
    if (Matches(path, "/nix/profile/bin/brook-steam") ||
        Matches(path, "/nix/profile/bin/brook-steam-soft"))
        return true;

    path = AfterPrefix(path, "/nix/store/");
    if (!path) return false;
    for (unsigned i = 0; i < 32; ++i) {
        const char c = *path++;
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z'))) return false;
    }
    path = AfterPrefix(path, "-brook-steam-launcher");
    if (!path) return false;
    if (*path != '-' && *path != '/') return false;
    while (*path && *path != '/') ++path;
    return Matches(path, "/bin/brook-steam");
}

// The signed desktop profile predates the Brook-private login1 bus. Steam's
// pressure-vessel assumes an explicit system bus address is exportable and
// tries to bind it inside its sandbox. Leave this desktop-only socket out of
// Steam's environment and preserve an independently configured system bus.
inline int DropBrookSteamSystemBus(const char** environment, int count)
{
    int kept = 0;
    for (int i = 0; i < count; ++i) {
        if (!steam_environment_detail::Matches(environment[i], BrookDesktopSystemBus))
            environment[kept++] = environment[i];
    }
    return kept;
}

} // namespace brook
