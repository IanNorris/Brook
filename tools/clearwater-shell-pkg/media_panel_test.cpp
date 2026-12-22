#include "session_services.h"
#include "media_panel_art.h"
#include <array>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/wait.h>
#include <unistd.h>

using namespace brook;
namespace {
constexpr char Path[] = "/org/mpris/MediaPlayer2";
constexpr char Track[] = "/fixture/track";
constexpr char PrimaryName[] = "org.mpris.MediaPlayer2.first";
constexpr char SecondaryName[] = "org.mpris.MediaPlayer2.second";
int panelFd, inputFd, enabledFd;
MediaPanelSnapshot panel{};
struct Fake {
    DBusConnection* bus;
    const char* title;
    const char* status;
    bool artwork, raise;
    unsigned commands = 0, requests = 0;
    std::string last;
};
DBusMessage* Artwork(const char* track, const char* sender, unsigned size, bool opaque)
{
    auto* reply = dbus_message_new(DBUS_MESSAGE_TYPE_METHOD_RETURN);
    assert(reply && dbus_message_set_sender(reply, sender));
    DBusMessageIter out, variant, fields, array;
    dbus_message_iter_init_append(reply, &out);
    assert(dbus_message_iter_open_container(&out, DBUS_TYPE_VARIANT, "(oay)", &variant));
    assert(dbus_message_iter_open_container(&variant, DBUS_TYPE_STRUCT, nullptr, &fields));
    assert(dbus_message_iter_append_basic(&fields, DBUS_TYPE_OBJECT_PATH, &track));
    assert(dbus_message_iter_open_container(&fields, DBUS_TYPE_ARRAY, "y", &array));
    std::array<unsigned char, 2308> pixels{};
    assert(size <= pixels.size());
    for (unsigned i = 0; i < size / 4; ++i) {
        pixels[4*i] = 0x45; pixels[4*i+1] = 0x23; pixels[4*i+2] = 0x12; pixels[4*i+3] = opaque ? 255 : 0;
    }
    const auto* bytes = pixels.data();
    assert(dbus_message_iter_append_fixed_array(&array, DBUS_TYPE_BYTE, &bytes, int(size)));
    assert(dbus_message_iter_close_container(&fields, &array));
    assert(dbus_message_iter_close_container(&variant, &fields));
    assert(dbus_message_iter_close_container(&out, &variant));
    return reply;
}
void ArtworkControls()
{
    auto check = [](const char* track, const char* sender, unsigned bytes, bool opaque, bool valid) {
        MediaPanelSnapshot view{};
        view.flags = MediaArtwork;
        view.art[0] = 0xffabcdefu;
        auto* reply = Artwork(track, sender, bytes, opaque);
        assert(ReadMediaPanelArt(reply, ":1.2", Track, view) == valid);
        assert((view.flags & MediaArtwork) == (valid ? MediaArtwork : 0u));
        assert(view.art[0] == (valid ? 0xff122345u : 0u));
        dbus_message_unref(reply);
    };
    check(Track, ":1.2", 2304, true, true);
    check(Track, ":1.3", 2304, true, false); // independently supplied sender identity
    check("/fixture/previous", ":1.2", 2304, true, false);
    check(Track, ":1.2", 2308, true, false);
    check(Track, ":1.2", 0, true, false);
    check(Track, ":1.2", 2304, false, false);
    auto* mismatched = dbus_message_new(DBUS_MESSAGE_TYPE_METHOD_RETURN);
    assert(mismatched && dbus_message_set_sender(mismatched, ":1.2"));
    MediaPanelSnapshot view{};
    assert(!ReadMediaPanelArt(mismatched, ":1.2", Track, view));
    dbus_message_unref(mismatched);
}
void Property(DBusMessageIter& dict, const char* key, int type, const void* value, const char* signature)
{
    DBusMessageIter pair, variant;
    assert(dbus_message_iter_open_container(&dict, DBUS_TYPE_DICT_ENTRY, nullptr, &pair));
    assert(dbus_message_iter_append_basic(&pair, DBUS_TYPE_STRING, &key));
    assert(dbus_message_iter_open_container(&pair, DBUS_TYPE_VARIANT, signature, &variant));
    assert(dbus_message_iter_append_basic(&variant, type, value));
    assert(dbus_message_iter_close_container(&pair, &variant));
    assert(dbus_message_iter_close_container(&dict, &pair));
}
DBusHandlerResult Respond(DBusConnection* bus, DBusMessage* msg, void* raw)
{
    auto& player = *static_cast<Fake*>(raw);
    if (!dbus_message_has_path(msg, Path) || dbus_message_get_type(msg) != DBUS_MESSAGE_TYPE_METHOD_CALL)
        return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
    if (dbus_message_has_interface(msg, "org.mpris.MediaPlayer2.Player") ||
        dbus_message_has_interface(msg, "org.mpris.MediaPlayer2")) {
        ++player.commands;
        player.last = dbus_message_get_member(msg);
        return DBUS_HANDLER_RESULT_HANDLED;
    }
    ++player.requests;
    auto* reply = dbus_message_new_method_return(msg);
    assert(reply);
    DBusMessageIter out;
    dbus_message_iter_init_append(reply, &out);
    if (dbus_message_is_method_call(msg, DBUS_INTERFACE_PROPERTIES, "GetAll")) {
        DBusMessageIter dict, pair, variant, metadata;
        assert(dbus_message_iter_open_container(&out, DBUS_TYPE_ARRAY, "{sv}", &dict));
        Property(dict, "PlaybackStatus", DBUS_TYPE_STRING, &player.status, "s");
        const dbus_bool_t yes = true;
        for (const char* key : {"CanControl", "CanPlay", "CanPause", "CanGoNext", "CanGoPrevious"})
            Property(dict, key, DBUS_TYPE_BOOLEAN, &yes, "b");
        const char* key = "Metadata", *track = Track;
        assert(dbus_message_iter_open_container(&dict, DBUS_TYPE_DICT_ENTRY, nullptr, &pair));
        assert(dbus_message_iter_append_basic(&pair, DBUS_TYPE_STRING, &key));
        assert(dbus_message_iter_open_container(&pair, DBUS_TYPE_VARIANT, "a{sv}", &variant));
        assert(dbus_message_iter_open_container(&variant, DBUS_TYPE_ARRAY, "{sv}", &metadata));
        Property(metadata, "xesam:title", DBUS_TYPE_STRING, &player.title, "s");
        Property(metadata, "mpris:trackid", DBUS_TYPE_OBJECT_PATH, &track, "o");
        assert(dbus_message_iter_close_container(&variant, &metadata));
        assert(dbus_message_iter_close_container(&pair, &variant));
        assert(dbus_message_iter_close_container(&dict, &pair));
        assert(dbus_message_iter_close_container(&out, &dict));
    } else if (dbus_message_is_method_call(msg, DBUS_INTERFACE_PROPERTIES, "Get")) {
        const char *iface = nullptr, *property = nullptr;
        assert(dbus_message_get_args(msg, nullptr, DBUS_TYPE_STRING, &iface, DBUS_TYPE_STRING, &property, DBUS_TYPE_INVALID));
        DBusMessageIter variant;
        if (!std::strcmp(property, "Artwork")) {
            dbus_message_unref(reply);
            if (player.artwork) {
                reply = Artwork(Track, dbus_bus_get_unique_name(bus), 2304, true);
                assert(dbus_message_set_reply_serial(reply, dbus_message_get_serial(msg)));
                assert(dbus_message_set_destination(reply, dbus_message_get_sender(msg)));
            } else reply = dbus_message_new_error(msg, DBUS_ERROR_UNKNOWN_PROPERTY, "No thumbnail");
        } else if (!std::strcmp(property, "CanRaise")) {
            const dbus_bool_t value = player.raise;
            assert(dbus_message_iter_open_container(&out, DBUS_TYPE_VARIANT, "b", &variant));
            assert(dbus_message_iter_append_basic(&variant, DBUS_TYPE_BOOLEAN, &value));
            assert(dbus_message_iter_close_container(&out, &variant));
        } else {
            assert(dbus_message_iter_open_container(&out, DBUS_TYPE_VARIANT, "s", &variant));
            assert(dbus_message_iter_append_basic(&variant, DBUS_TYPE_STRING, &player.status));
            assert(dbus_message_iter_close_container(&out, &variant));
        }
    } else {
        dbus_message_unref(reply);
        return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
    }
    assert(reply && dbus_connection_send(bus, reply, nullptr));
    dbus_message_unref(reply);
    return DBUS_HANDLER_RESULT_HANDLED;
}
bool Publish(const ChromeTrayState&) { return true; }
bool PublishPanel(const MediaPanelSnapshot& value) {
    assert(ValidMediaPanel(value));
    return write(panelFd, &value, sizeof(value)) == sizeof(value);
}
void ClearPanel() { MediaPanelSnapshot value{}; assert(write(panelFd, &value, sizeof(value)) == sizeof(value)); }
bool Enabled() {
    static bool enabled = true;
    char value;
    while (read(enabledFd, &value, 1) == 1) enabled = value != 0;
    return enabled;
}
int ReadInput(TrayInput& event) {
    const auto size = read(inputFd, &event, sizeof(event));
    return size == sizeof(event) ? 1 : size < 0 && errno == EAGAIN ? 0 : -1;
}
void Input(uint32_t generation, MediaPanelAction action) {
    const TrayInput event{TrayInputKind::MediaPanelAction, generation, int32_t(action), 0, 0};
    assert(write(inputFd, &event, sizeof(event)) == sizeof(event));
}
void StatusChanged(Fake& player, const char* status)
{
    player.status = status;
    auto* message = dbus_message_new_signal(Path, DBUS_INTERFACE_PROPERTIES, "PropertiesChanged");
    assert(message);
    DBusMessageIter args, dict, invalidated;
    dbus_message_iter_init_append(message, &args);
    const char* iface = "org.mpris.MediaPlayer2.Player";
    assert(dbus_message_iter_append_basic(&args, DBUS_TYPE_STRING, &iface));
    assert(dbus_message_iter_open_container(&args, DBUS_TYPE_ARRAY, "{sv}", &dict));
    Property(dict, "PlaybackStatus", DBUS_TYPE_STRING, &player.status, "s");
    assert(dbus_message_iter_close_container(&args, &dict));
    assert(dbus_message_iter_open_container(&args, DBUS_TYPE_ARRAY, "s", &invalidated));
    assert(dbus_message_iter_close_container(&args, &invalidated));
    assert(dbus_connection_send(player.bus, message, nullptr));
    dbus_message_unref(message);
}
void Claim(Fake& player, const char* name) {
    assert(dbus_bus_request_name(player.bus, name, DBUS_NAME_FLAG_DO_NOT_QUEUE, nullptr) == DBUS_REQUEST_NAME_REPLY_PRIMARY_OWNER);
}
void Release(Fake& player, const char* name) {
    assert(dbus_bus_release_name(player.bus, name, nullptr) == DBUS_RELEASE_NAME_REPLY_RELEASED);
}
}
int main()
{
    ArtworkControls();
    int panels[2], inputs[2], enabled[2];
    assert(!pipe(panels) && !pipe(inputs) && !pipe(enabled));
    for (int fd : {panels[0], inputs[0], enabled[0]}) assert(fcntl(fd, F_SETFL, O_NONBLOCK) == 0);
    const auto parent = getpid(), child = fork();
    assert(child >= 0);
    if (!child) {
        close(panels[0]); close(inputs[1]); close(enabled[1]);
        panelFd = panels[1]; inputFd = inputs[0]; enabledFd = enabled[0];
        _exit(RunSessionServices(Publish, ReadInput, parent, nullptr, {Enabled, PublishPanel, ClearPanel}));
    }
    close(panels[1]); close(inputs[0]); close(enabled[0]);
    panelFd = panels[0]; inputFd = inputs[1];
    Fake first{dbus_bus_get_private(DBUS_BUS_SESSION, nullptr), "Straße Café", "Playing", true, true, 0, 0, {}};
    Fake second{dbus_bus_get_private(DBUS_BUS_SESSION, nullptr), "Straße Cafe\xcc\x81", "Paused", false, false, 0, 0, {}};
    Fake churn{dbus_bus_get_private(DBUS_BUS_SESSION, nullptr), "Churn fixture", "Stopped", false, false, 0, 0, {}};
    assert(first.bus && second.bus && churn.bus);
    for (auto* player : {&first, &second, &churn}) assert(dbus_connection_add_filter(player->bus, Respond, player, nullptr));
    auto pump = [&] {
        dbus_connection_read_write_dispatch(first.bus, 10);
        dbus_connection_read_write_dispatch(second.bus, 10);
        dbus_connection_read_write_dispatch(churn.bus, 10);
        MediaPanelSnapshot value{};
        while (read(panelFd, &value, sizeof(value)) == sizeof(value)) panel = value;
    };
    auto wait = [&](auto condition) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(6);
        while (!condition()) { pump(); assert(std::chrono::steady_clock::now() < deadline); }
    };
    Claim(first, PrimaryName);
    Claim(second, SecondaryName);
    wait([&] { return panel.generation && !std::strcmp(panel.title, first.title); });
    const uint32_t firstGeneration = panel.generation;
    assert(panel.flags & MediaArtwork && panel.flags & MediaRaise && panel.art[0] == 0xff122345u);
    Input(firstGeneration, MediaPanelAction::Toggle);
    wait([&] { return first.last == "PlayPause"; });
    Input(firstGeneration, MediaPanelAction::Raise);
    wait([&] { return first.last == "Raise"; });
    StatusChanged(first, "Paused");
    StatusChanged(second, "Playing");
    const unsigned requestsBeforeChurn = first.requests + second.requests + churn.requests;
    const auto churnUntil = std::chrono::steady_clock::now() + std::chrono::milliseconds(1400);
    bool changedDuringChurn = false;
    while (std::chrono::steady_clock::now() < churnUntil) {
        Claim(churn, "org.mpris.MediaPlayer2.churn");
        Release(churn, "org.mpris.MediaPlayer2.churn");
        pump();
        changedDuringChurn |= panel.generation > firstGeneration && !std::strcmp(panel.title, second.title);
    }
    assert(changedDuringChurn);
    assert(first.requests + second.requests + churn.requests - requestsBeforeChurn <= 50);
    wait([&] { return panel.generation > firstGeneration && !std::strcmp(panel.title, second.title); });
    const uint32_t alternateGeneration = panel.generation;
    StatusChanged(second, "Paused");
    StatusChanged(first, "Playing");
    wait([&] { return panel.generation > alternateGeneration && !std::strcmp(panel.title, first.title); });
    Release(first, PrimaryName);
    wait([&] { return panel.generation && !std::strcmp(panel.title, second.title); });
    assert(panel.generation > firstGeneration && !(panel.flags & (MediaArtwork | MediaRaise)));
    const uint32_t secondGeneration = panel.generation;
    Input(firstGeneration, MediaPanelAction::Next);
    Input(secondGeneration, MediaPanelAction::Next);
    wait([&] { return second.last == "Next"; });
    assert(first.commands == 2 && second.commands == 1);
    char off = 0;
    assert(write(enabled[1], &off, 1) == 1);
    wait([&] { return !panel.generation; });
    Input(secondGeneration, MediaPanelAction::Toggle);
    pump(); pump();
    const unsigned quietRequests = second.requests;
    const auto quietUntil = std::chrono::steady_clock::now() + std::chrono::milliseconds(650);
    while (std::chrono::steady_clock::now() < quietUntil) pump();
    assert(!panel.generation && second.requests == quietRequests);
    const std::string cappedTitle = std::string(126, 'a') + "é";
    second.title = cappedTitle.c_str();
    char on = 1;
    assert(write(enabled[1], &on, 1) == 1);
    wait([&] { return panel.generation > secondGeneration; });
    assert(ValidMediaPanel(panel) && std::string(panel.title) == std::string(126, 'a'));
    assert(second.commands == 1);
    // Existing global media-key routing still addresses the chosen player.
    const TrayInput key{TrayInputKind::MediaKey, 0, 164, 0, 0};
    assert(write(inputFd, &key, sizeof(key)) == sizeof(key));
    wait([&] { return second.last == "PlayPause"; });
    Release(second, SecondaryName);
    wait([&] { return !panel.generation; });
    pump(); pump();
    const unsigned noPlayerRequests = first.requests + second.requests + churn.requests;
    const auto emptyUntil = std::chrono::steady_clock::now() + std::chrono::milliseconds(350);
    while (std::chrono::steady_clock::now() < emptyUntil) pump();
    assert(!panel.generation && first.requests + second.requests + churn.requests == noPlayerRequests);
    close(inputFd); close(enabled[1]);
    int status = 0;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    for (auto* player : {&first, &second, &churn}) { dbus_connection_close(player->bus); dbus_connection_unref(player->bus); }
    close(panelFd);
    std::puts("MEDIA_PANEL_SESSION two players, owner turnover, bounded art, stale action and disabled state OK");
}
