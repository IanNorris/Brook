#pragma once
#include "chrome_media.h"
#include <dbus/dbus.h>
#include <cstring>

namespace brook {
// The optional property is (oay): track identity and opaque BGRA thumbnail.
// libdbus owns the message bytes. Check sender, types, identity, fixed array
// length and opacity before conversion, with no per-art allocation or URL.
inline bool ReadMediaPanelArt(DBusMessage* reply, const char* owner, const char* track,
                              MediaPanelSnapshot& view)
{
    view.flags &= ~MediaArtwork;
    std::memset(view.art, 0, sizeof(view.art));
    if (!reply || !owner || !track || !*track || dbus_message_get_type(reply) != DBUS_MESSAGE_TYPE_METHOD_RETURN ||
        !dbus_message_has_sender(reply, owner) || !dbus_message_has_signature(reply, "v")) return false;
    DBusMessageIter variant, structure, field, array;
    dbus_message_iter_init(reply, &variant);
    dbus_message_iter_recurse(&variant, &structure);
    if (dbus_message_iter_get_arg_type(&structure) != DBUS_TYPE_STRUCT) return false;
    dbus_message_iter_recurse(&structure, &field);
    if (dbus_message_iter_get_arg_type(&field) != DBUS_TYPE_OBJECT_PATH) return false;
    const char* identity = nullptr;
    dbus_message_iter_get_basic(&field, &identity);
    if (!identity || std::strcmp(identity, track) || !dbus_message_iter_next(&field) ||
        dbus_message_iter_get_arg_type(&field) != DBUS_TYPE_ARRAY ||
        dbus_message_iter_get_element_type(&field) != DBUS_TYPE_BYTE) return false;
    dbus_message_iter_recurse(&field, &array);
    const unsigned char* bytes = nullptr;
    int size = 0;
    dbus_message_iter_get_fixed_array(&array, &bytes, &size);
    if (!bytes || size != int(MediaArtPixels * 4) || dbus_message_iter_next(&field)) return false;
    for (unsigned i = 0; i < MediaArtPixels; ++i) if (bytes[4 * i + 3] != 255) return false;
    for (unsigned i = 0; i < MediaArtPixels; ++i)
        view.art[i] = uint32_t(bytes[4*i]) | uint32_t(bytes[4*i+1]) << 8 |
                      uint32_t(bytes[4*i+2]) << 16 | uint32_t(bytes[4*i+3]) << 24;
    view.flags |= MediaArtwork;
    return true;
}
} // namespace brook
