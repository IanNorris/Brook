#pragma once

#include <stddef.h>

inline char LauncherFoldIdentity(char ch)
{
    return ch >= 'A' && ch <= 'Z' ? char(ch + 'a' - 'A') : ch;
}

inline bool LauncherIdentityMatches(const char* windowId, const char* key)
{
    if (!*windowId || !*key) return false;
    while (*key && LauncherFoldIdentity(*windowId) == LauncherFoldIdentity(*key)) {
        ++windowId;
        ++key;
    }
    if (*key) return false;
    // Electron and SDL may publish the complete desktop filename.
    if (!*windowId) return true;
    for (const char* suffix = ".desktop"; *suffix; ++windowId, ++suffix)
        if (LauncherFoldIdentity(*windowId) != *suffix) return false;
    return !*windowId;
}

template<typename Item>
unsigned LauncherWindowIdentityRank(const Item& item, const char* windowId)
{
    if (LauncherIdentityMatches(windowId, item.appId)) return 4;
    if (LauncherIdentityMatches(windowId, item.startupClass)) return 3;
    if (LauncherIdentityMatches(windowId, item.iconName)) return 2;
    const char* shortClass = item.startupClass;
    for (const char* p = item.startupClass; *p; ++p)
        if (*p == '.') shortClass = p + 1;
    // Accept a short product name only if it agrees with the desktop label.
    return shortClass != item.startupClass &&
        LauncherIdentityMatches(windowId, shortClass) &&
        LauncherIdentityMatches(windowId, item.title) ? 1 : 0;
}

template<typename Item>
const Item* FindLauncherWindowItem(const Item* items, size_t count,
                                   const char* catalogId, const char* windowId)
{
    const Item* result = nullptr;
    unsigned best = 0;
    for (size_t i = 0; i < count; ++i) {
        const auto& item = items[i];
        if (!item.valid) continue;
        if (*catalogId) {
            const char* a = catalogId;
            const char* b = item.catalogId;
            while (*a && *a == *b) { ++a; ++b; }
            if (!*a && !*b) return &item;
        }
        const unsigned rank = LauncherWindowIdentityRank(item, windowId);
        if (!rank || rank < best) continue;
        result = rank > best ? &item : nullptr;
        best = rank;
    }
    return result;
}
