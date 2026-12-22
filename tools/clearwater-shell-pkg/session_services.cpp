#include "session_services.h"
#include "media_panel_art.h"

#include <dbus/dbus.h>
#include <png.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <unistd.h>
#include <vector>

namespace brook {
namespace {
using Clock = std::chrono::steady_clock;
constexpr char Watcher[] = "org.kde.StatusNotifierWatcher";
constexpr char WatcherPath[] = "/StatusNotifierWatcher";
constexpr char ItemInterface[] = "org.kde.StatusNotifierItem";
constexpr char MenuInterface[] = "com.canonical.dbusmenu";
constexpr char Notifications[] = "org.freedesktop.Notifications";
constexpr char NotificationsPath[] = "/org/freedesktop/Notifications";
constexpr char MprisPrefix[] = "org.mpris.MediaPlayer2.";
constexpr char MprisPath[] = "/org/mpris/MediaPlayer2";
constexpr char MprisPlayer[] = "org.mpris.MediaPlayer2.Player";
constexpr unsigned MprisPlayerLimit = 16;
constexpr int32_t MenuBack = INT32_MIN;
constexpr unsigned ItemStorage = 32, ItemsPerSender = 4, NoticeStorage = 12;
constexpr auto LayoutTimeout = std::chrono::milliseconds(1500);
constexpr auto ItemTimeout = std::chrono::seconds(2);
constexpr unsigned ItemRefreshRetries = 2;
enum class MenuFetch { Open, Refresh };

using Message = std::unique_ptr<DBusMessage, decltype(&dbus_message_unref)>;
Message Hold(DBusMessage* m) { return Message(m, dbus_message_unref); }
struct CancelPending {
    void operator()(DBusPendingCall* call) const
    {
        dbus_pending_call_cancel(call);
        dbus_pending_call_unref(call);
    }
};
using PendingCall = std::unique_ptr<DBusPendingCall, CancelPending>;

struct TimedCall {
    PendingCall pending;
    Clock::time_point deadline{};

    bool Ready() const {
        return pending && (dbus_pending_call_get_completed(pending.get()) || Clock::now() >= deadline);
    }
    Message TakeReply() {
        auto reply = Hold(dbus_pending_call_get_completed(pending.get())
            ? dbus_pending_call_steal_reply(pending.get()) : nullptr);
        pending.reset();
        return reply;
    }
};

bool Same(const char* a, const char* b) { return a && b && std::strcmp(a, b) == 0; }

template<size_t N> void CopyText(char (&out)[N], const char* from)
{
    size_t i = 0;
    if (from) for (; i + 1 < N && from[i]; ++i)
        out[i] = static_cast<unsigned char>(from[i]) < 32 ? ' ' : from[i];
    out[i] = 0;
}

const char* Text(DBusMessageIter iter)
{
    const char* s = nullptr;
    const int type = dbus_message_iter_get_arg_type(&iter);
    if (type == DBUS_TYPE_STRING || type == DBUS_TYPE_OBJECT_PATH)
        dbus_message_iter_get_basic(&iter, &s);
    return s;
}
bool Boolean(DBusMessageIter iter, bool fallback = false)
{
    if (dbus_message_iter_get_arg_type(&iter) != DBUS_TYPE_BOOLEAN) return fallback;
    dbus_bool_t value;
    dbus_message_iter_get_basic(&iter, &value);
    return value;
}
int32_t Number(DBusMessageIter iter)
{
    int32_t value = 0;
    if (dbus_message_iter_get_arg_type(&iter) == DBUS_TYPE_INT32)
        dbus_message_iter_get_basic(&iter, &value);
    return value;
}
DBusMessageIter Into(DBusMessageIter& iter)
{
    DBusMessageIter nested{};
    dbus_message_iter_recurse(&iter, &nested);
    return nested;
}
template<typename Handle> void Properties(DBusMessageIter dict, Handle&& handle)
{
    if (dbus_message_iter_get_arg_type(&dict) != DBUS_TYPE_ARRAY) return;
    for (auto pair = Into(dict); dbus_message_iter_get_arg_type(&pair) == DBUS_TYPE_DICT_ENTRY;
         dbus_message_iter_next(&pair)) {
        auto entry = Into(pair);
        const auto* key = Text(entry);
        dbus_message_iter_next(&entry);
        if (key && dbus_message_iter_get_arg_type(&entry) == DBUS_TYPE_VARIANT)
            handle(key, Into(entry));
    }
}

bool Pixels(DBusMessageIter list, uint32_t (&out)[TrayIconWords])
{
    if (dbus_message_iter_get_arg_type(&list) != DBUS_TYPE_ARRAY) return false;
    for (auto image = Into(list); dbus_message_iter_get_arg_type(&image) == DBUS_TYPE_STRUCT;
         dbus_message_iter_next(&image)) {
        auto members = Into(image);
        const int width = Number(members);
        dbus_message_iter_next(&members);
        const int height = Number(members);
        dbus_message_iter_next(&members);
        if (width <= 0 || height <= 0 || width > 256 || height > 256 ||
            dbus_message_iter_get_arg_type(&members) != DBUS_TYPE_ARRAY ||
            dbus_message_iter_get_element_type(&members) != DBUS_TYPE_BYTE) continue;
        auto array = Into(members);
        const unsigned char* bytes = nullptr;
        int count = 0;
        dbus_message_iter_get_fixed_array(&array, &bytes, &count);
        if (!bytes || count != width * height * 4) continue;
        for (int y = 0; y < 24; ++y)
            for (int x = 0; x < 24; ++x) {
                const auto* pixel = bytes + 4 * ((y * height / 24) * width + x * width / 24);
                out[y * 24 + x] = uint32_t(pixel[0]) << 24 | uint32_t(pixel[1]) << 16 |
                                 uint32_t(pixel[2]) << 8 | pixel[3];
            }
        return true;
    }
    return false;
}

bool IconName(const std::string& name, uint32_t (&out)[TrayIconWords])
{
    if (name.empty() || name.size() > 120 || name.find("..") != std::string::npos) return false;
    for (char c : name)
        if (!(c >= 'a' && c <= 'z') && !(c >= 'A' && c <= 'Z') && !(c >= '0' && c <= '9') &&
            c != '-' && c != '_' && c != '.') return false;
    for (const char* size : {"24x24", "32x32", "48x48", "22x22", "16x16", "64x64", "128x128"}) {
        const auto path = std::string("/nix/profile/share/icons/hicolor/") + size + "/apps/" + name + ".png";
        png_image image{};
        image.version = PNG_IMAGE_VERSION;
        if (!png_image_begin_read_from_file(&image, path.c_str())) continue;
        if (!image.width || !image.height || image.width > 256 || image.height > 256) {
            png_image_free(&image);
            continue;
        }
        image.format = PNG_FORMAT_RGBA;
        std::vector<unsigned char> bytes(PNG_IMAGE_SIZE(image));
        const unsigned width = image.width, height = image.height;
        const bool ok = png_image_finish_read(&image, nullptr, bytes.data(), 0, nullptr);
        png_image_free(&image);
        if (!ok) continue;
        for (unsigned y = 0; y < 24; ++y)
            for (unsigned x = 0; x < 24; ++x) {
                const auto* p = bytes.data() + 4 * ((y * height / 24) * width + x * width / 24);
                out[y * 24 + x] = uint32_t(p[3]) << 24 | uint32_t(p[0]) << 16 |
                                 uint32_t(p[1]) << 8 | p[2];
            }
        return true;
    }
    return false;
}

struct Item {
    std::string bus, owner, path, menu;
    TimedCall refresh;
    PendingCall activation;
    ChromeTrayItem view{};
    Clock::time_point refreshAfter{};
    unsigned retries = 0;
    bool answered = false;
    bool expired = false;
    bool isMenu = false;
    bool visible = false;
    bool dirty = true;
};
struct Notice {
    ChromeNotice view{};
    SystemNoticeSeverity severity{};
    uint32_t revision{};
    std::array<std::string, NoticeActionLimit> keys;
    std::string owner;
    Clock::time_point deadline;
};

struct PanelCandidate {
    std::string name, owner, track;
    MediaPanelSnapshot view{};
    unsigned status = 0; // stopped, paused, playing
};
enum class PanelStage { Idle, Owner, Properties, Raise, Artwork, Confirm };

void PanelTitle(char (&title)[128], const char* value)
{
    std::memset(title, 0, sizeof(title));
    if (!value) return;
    const unsigned length = unsigned(strnlen(value, 128));
    unsigned in = 0, out = 0;
    while (in < length && out + 1 < sizeof(title)) {
        const unsigned count = MediaTitleScalar(value + in, length - in);
        if (!count) {
            // Keep the result valid even when the title ends at the bound.
            if (static_cast<unsigned char>(value[in]) >= 0x80) break;
            title[out++] = ' ';
            ++in;
        } else {
            if (out + count >= sizeof(title)) break;
            std::memcpy(title + out, value + in, count);
            in += count;
            out += count;
        }
    }
}
bool ReplyFrom(const Message& reply, const char* sender, const char* signature)
{
    return reply && dbus_message_get_type(reply.get()) == DBUS_MESSAGE_TYPE_METHOD_RETURN &&
           Same(dbus_message_get_sender(reply.get()), sender) && dbus_message_has_signature(reply.get(), signature);
}
std::string NameOwner(const Message& reply)
{
    if (!ReplyFrom(reply, DBUS_SERVICE_DBUS, "s")) return {};
    DBusMessageIter iter;
    dbus_message_iter_init(reply.get(), &iter);
    const char* value = Text(iter);
    return value && value[0] == ':' && strnlen(value, 256) < 256 ? value : "";
}
bool PanelProperties(const Message& reply, PanelCandidate& candidate)
{
    if (!ReplyFrom(reply, candidate.owner.c_str(), "a{sv}")) return false;
    DBusMessageIter array;
    dbus_message_iter_init(reply.get(), &array);
    bool control = false, play = false, pause = false, previous = false, next = false, status = false;
    auto dict = Into(array);
    for (unsigned n = 0; dbus_message_iter_get_arg_type(&dict) == DBUS_TYPE_DICT_ENTRY && n < 128;
         ++n, dbus_message_iter_next(&dict)) {
        auto pair = Into(dict);
        const char* key = Text(pair);
        if (!key || !dbus_message_iter_next(&pair) || dbus_message_iter_get_arg_type(&pair) != DBUS_TYPE_VARIANT) continue;
        auto value = Into(pair);
        if (Same(key, "PlaybackStatus")) {
            const char* state = Text(value);
            status = Same(state, "Playing") || Same(state, "Paused") || Same(state, "Stopped");
            candidate.status = Same(state, "Playing") ? 2 : Same(state, "Paused") ? 1 : 0;
        } else if (Same(key, "CanControl")) control = Boolean(value);
        else if (Same(key, "CanPlay")) play = Boolean(value);
        else if (Same(key, "CanPause")) pause = Boolean(value);
        else if (Same(key, "CanGoPrevious")) previous = Boolean(value);
        else if (Same(key, "CanGoNext")) next = Boolean(value);
        else if (Same(key, "Metadata") && dbus_message_iter_get_arg_type(&value) == DBUS_TYPE_ARRAY) {
            auto metadata = Into(value);
            for (unsigned m = 0; dbus_message_iter_get_arg_type(&metadata) == DBUS_TYPE_DICT_ENTRY && m < 64;
                 ++m, dbus_message_iter_next(&metadata)) {
                auto entry = Into(metadata);
                const char* field = Text(entry);
                if (!field || !dbus_message_iter_next(&entry) || dbus_message_iter_get_arg_type(&entry) != DBUS_TYPE_VARIANT) continue;
                auto item = Into(entry);
                if (Same(field, "xesam:title") && dbus_message_iter_get_arg_type(&item) == DBUS_TYPE_STRING)
                    PanelTitle(candidate.view.title, Text(item));
                else if (Same(field, "mpris:trackid") && dbus_message_iter_get_arg_type(&item) == DBUS_TYPE_OBJECT_PATH) {
                    const char* track = Text(item);
                    if (track && strnlen(track, 256) < 256) candidate.track = track;
                }
            }
        }
    }
    if (!status) return false;
    if (!candidate.view.title[0]) PanelTitle(candidate.view.title, "Media player");
    if (candidate.status == 2) candidate.view.flags |= MediaPlaying;
    if (control) {
        if (previous) candidate.view.flags |= MediaPrevious;
        if (next) candidate.view.flags |= MediaNext;
        if (candidate.status == 2 ? pause : play) candidate.view.flags |= MediaToggle;
    }
    return true;
}


struct Session {
    explicit Session(DBusConnection* connection) : bus(connection) {}

    DBusConnection* bus;
    std::vector<Item> items;
    std::vector<Notice> notices;
    struct HistoryRow { uint32_t id; ChromeNoticeHistoryItem item; };
    std::vector<HistoryRow> history;
    uint32_t nextId = 1;
    uint32_t menuOwner = 0;
    int32_t menuNode = 0;
    std::vector<ChromeTrayMenuRow> menu;
    TimedCall layout;
    uint32_t layoutOwner = 0;
    int32_t layoutNode = 0;
    bool layoutDirty = false;
    TrayInput contextFallback{};
    ChromeTrayState last{};
    std::vector<std::string> players;  // MPRIS bus names, most recent last
    unsigned publishedPlayers = ~0u;
    MediaPanelCallbacks panel{};
    uint32_t* panelGeneration = nullptr; // persists across private bus reconnects
    PanelStage panelStage = PanelStage::Idle;
    TimedCall panelCall, panelActionCall;
    PanelCandidate candidate, fallback, displayed;
    unsigned scanIndex = 0;
    Clock::time_point panelAfter{}, panelCheckAfter{}, panelScanNotBefore{};
    bool panelEnabled = false, panelDirty = false;
    std::vector<std::string> panelOwners, panelScanNames;
    TrayInput panelAction{};


    uint32_t Id() { if (nextId == 0x80000000u) nextId = 1; return nextId++; }

    void Send(Message message)
    {
        if (message) dbus_connection_send(bus, message.get(), nullptr);
    }
    Message Request(Message request)
    {
        return Hold(request ? dbus_connection_send_with_reply_and_block(bus, request.get(), 200, nullptr) : nullptr);
    }
    void Error(DBusMessage* m, const char* reason)
    {
        Send(Hold(dbus_message_new_error(m, DBUS_ERROR_INVALID_ARGS, reason)));
    }
    bool Empty(DBusMessage* m)
    {
        Send(Hold(dbus_message_new_method_return(m)));
        return true;
    }
    void SignalItem(const char* name, const Item& item)
    {
        auto m = Hold(dbus_message_new_signal(WatcherPath, Watcher, name));
        const std::string full = item.bus + item.path;
        const char* p = full.c_str();
        if (m && dbus_message_append_args(m.get(), DBUS_TYPE_STRING, &p, DBUS_TYPE_INVALID)) Send(std::move(m));
    }

    std::vector<Item>::iterator RemoveItem(std::vector<Item>::iterator item)
    {
        if (menuOwner == item->view.id || layoutOwner == item->view.id) CloseMenu();
        SignalItem("StatusNotifierItemUnregistered", *item);
        return items.erase(item);
    }

    void Remove(const char* owner)
    {
        for (auto it = items.begin(); it != items.end();) {
            if (it->owner == owner) it = RemoveItem(it);
            else ++it;
        }
    }

    bool ReclaimItem(const char* owner)
    {
        const auto expired = std::find_if(items.begin(), items.end(), [&](const auto& item) {
            return item.expired && !item.answered && (!owner || item.owner == owner);
        });
        if (expired == items.end()) return false;
        RemoveItem(expired);
        return true;
    }

    bool RegisterItem(DBusMessage* m)
    {
        const char* supplied = nullptr;
        const char* sender = dbus_message_get_sender(m);
        if (!sender || !dbus_message_get_args(m, nullptr, DBUS_TYPE_STRING, &supplied, DBUS_TYPE_INVALID) ||
            !supplied || !*supplied || std::strlen(supplied) > 240) {
            Error(m, "Expected a service name or object path");
            return true;
        }
        const bool object = supplied[0] == '/';
        const char* path = object ? supplied : "/StatusNotifierItem";
        const char* name = object ? sender : supplied;
        if (!dbus_validate_path(path, nullptr) || !dbus_validate_bus_name(name, nullptr)) {
            Error(m, "Invalid StatusNotifierItem address");
            return true;
        }
        if (!Same(sender, name)) {
            auto request = Hold(dbus_message_new_method_call(DBUS_SERVICE_DBUS, DBUS_PATH_DBUS, DBUS_INTERFACE_DBUS, "GetNameOwner"));
            if (request) dbus_message_append_args(request.get(), DBUS_TYPE_STRING, &name, DBUS_TYPE_INVALID);
            auto reply = Request(std::move(request));
            const char* owner = nullptr;
            if (!reply || !dbus_message_get_args(reply.get(), nullptr, DBUS_TYPE_STRING, &owner, DBUS_TYPE_INVALID) ||
                !Same(owner, sender)) {
                Error(m, "Service name is not owned by the caller");
                return true;
            }
        }
        unsigned owned = 0;
        for (const auto& item : items) {
            if (item.owner != sender) continue;
            if (item.path == path) return Empty(m);
            ++owned;
        }
        if (owned >= ItemsPerSender && !ReclaimItem(sender)) {
            Error(m, "Too many StatusNotifierItems from this sender");
            return true;
        }
        if (items.size() == ItemStorage && !ReclaimItem(nullptr)) {
            Error(m, "Too many StatusNotifierItems");
            return true;
        }
        Item item;
        item.bus = name;
        item.owner = sender;
        item.path = path;
        item.view.id = Id();
        items.push_back(std::move(item));
        Empty(m);
        SignalItem("StatusNotifierItemRegistered", items.back());
        return true;
    }

    static const char* Signature(const char* key)
    {
        if (Same(key, "RegisteredStatusNotifierItems")) return "as";
        if (Same(key, "IsStatusNotifierHostRegistered")) return "b";
        if (Same(key, "ProtocolVersion")) return "i";
        return nullptr;
    }

    void WatcherProperty(DBusMessageIter& parent, const char* key)
    {
        DBusMessageIter value;
        dbus_message_iter_open_container(&parent, DBUS_TYPE_VARIANT, Signature(key), &value);
        if (Same(key, "RegisteredStatusNotifierItems")) {
            DBusMessageIter array;
            dbus_message_iter_open_container(&value, DBUS_TYPE_ARRAY, "s", &array);
            for (const auto& item : items) {
                const std::string full = item.bus + item.path;
                const char* p = full.c_str();
                dbus_message_iter_append_basic(&array, DBUS_TYPE_STRING, &p);
            }
            dbus_message_iter_close_container(&value, &array);
        } else if (Same(key, "IsStatusNotifierHostRegistered")) {
            const dbus_bool_t yes = true;
            dbus_message_iter_append_basic(&value, DBUS_TYPE_BOOLEAN, &yes);
        } else {
            const int32_t version = 0;
            dbus_message_iter_append_basic(&value, DBUS_TYPE_INT32, &version);
        }
        dbus_message_iter_close_container(&parent, &value);
    }

    bool WatcherProperties(DBusMessage* m)
    {
        const bool all = dbus_message_is_method_call(m, DBUS_INTERFACE_PROPERTIES, "GetAll");
        const char* iface = nullptr;
        const char* key = nullptr;
        const bool ok = all ?
            dbus_message_get_args(m, nullptr, DBUS_TYPE_STRING, &iface, DBUS_TYPE_INVALID) :
            dbus_message_get_args(m, nullptr, DBUS_TYPE_STRING, &iface, DBUS_TYPE_STRING, &key, DBUS_TYPE_INVALID);
        if (!ok || !Same(iface, Watcher) || (!all && !Signature(key))) {
            Error(m, "Unknown watcher property");
            return true;
        }
        auto reply = Hold(dbus_message_new_method_return(m));
        if (!reply) return true;
        DBusMessageIter output, dict;
        dbus_message_iter_init_append(reply.get(), &output);
        if (!all) WatcherProperty(output, key);
        else {
            dbus_message_iter_open_container(&output, DBUS_TYPE_ARRAY, "{sv}", &dict);
            for (const char* prop : {"RegisteredStatusNotifierItems", "IsStatusNotifierHostRegistered", "ProtocolVersion"}) {
                DBusMessageIter pair;
                dbus_message_iter_open_container(&dict, DBUS_TYPE_DICT_ENTRY, nullptr, &pair);
                dbus_message_iter_append_basic(&pair, DBUS_TYPE_STRING, &prop);
                WatcherProperty(pair, prop);
                dbus_message_iter_close_container(&dict, &pair);
            }
            dbus_message_iter_close_container(&output, &dict);
        }
        Send(std::move(reply));
        return true;
    }

    bool StartCall(TimedCall& call, const Message& request, std::chrono::milliseconds timeout)
    {
        DBusPendingCall* pending = nullptr;
        if (!request || !dbus_connection_send_with_reply(bus, request.get(), &pending, int(timeout.count())) || !pending)
            return false;
        call.pending.reset(pending);
        // Enforce a deadline even while this connection services other messages.
        call.deadline = Clock::now() + timeout;
        return true;
    }

    void RetryItem(Item& item, bool timedOut, Clock::time_point now)
    {
        // A first error can be a client registering before it exports its
        // object. Retry once. Give expired registrations a chance to send a
        // later change signal until somebody needs the slot.
        if (!item.answered && (timedOut || item.retries)) item.expired = true;
        else if (item.retries < ItemRefreshRetries) {
            ++item.retries;
            item.dirty = true;
        }
        // Further change signals may request refreshes after automatic
        // retries run out. Back off even if signals keep arriving.
        item.refreshAfter = now + std::chrono::milliseconds(250 * std::max(1u, item.retries));
    }

    void RefreshItems()
    {
        const auto now = Clock::now();
        for (auto& item : items) {
            if (item.refresh.Ready()) {
                auto reply = item.refresh.TakeReply();
                const bool timedOut = !reply || (dbus_message_get_type(reply.get()) == DBUS_MESSAGE_TYPE_ERROR &&
                                                Same(dbus_message_get_error_name(reply.get()), DBUS_ERROR_NO_REPLY));
                if (UpdateItem(item, std::move(reply))) {
                    item.answered = true;
                    item.expired = false;
                    item.retries = 0;
                    item.refreshAfter = {};
                } else RetryItem(item, timedOut, now);
            }
            if (!item.dirty || item.refresh.pending || now < item.refreshAfter) continue;
            item.dirty = false;
            auto request = Hold(dbus_message_new_method_call(item.owner.c_str(), item.path.c_str(),
                                                            DBUS_INTERFACE_PROPERTIES, "GetAll"));
            const char* interface = ItemInterface;
            if (!request || !dbus_message_append_args(request.get(), DBUS_TYPE_STRING, &interface, DBUS_TYPE_INVALID) ||
                !StartCall(item.refresh, request, ItemTimeout)) RetryItem(item, false, now);
        }
    }

    bool UpdateItem(Item& item, Message reply)
    {
        DBusMessageIter dict{};
        if (!reply || dbus_message_get_type(reply.get()) != DBUS_MESSAGE_TYPE_METHOD_RETURN ||
            !dbus_message_has_signature(reply.get(), "a{sv}") || !dbus_message_iter_init(reply.get(), &dict))
            return false;

        ChromeTrayItem view{};
        view.id = item.view.id;
        item.visible = true;
        item.isMenu = false;
        std::string menuPath;
        std::string name, attention;
        uint32_t attentionPixels[TrayIconWords]{};
        bool hasAttention = false;
        Properties(dict, [&](const char* key, DBusMessageIter value) {
            const char* text = Text(value);
            if (Same(key, "Status")) {
                item.visible = !Same(text, "Passive");
                view.attention = Same(text, "NeedsAttention");
            } else if (Same(key, "Title")) CopyText(view.title, text);
            else if (Same(key, "Id") && !view.title[0]) CopyText(view.title, text);
            else if (Same(key, "IconName") && text) name = text;
            else if (Same(key, "AttentionIconName") && text) attention = text;
            else if (Same(key, "IconPixmap")) view.hasIcon = Pixels(value, view.icon);
            else if (Same(key, "AttentionIconPixmap")) hasAttention = Pixels(value, attentionPixels);
            else if (Same(key, "Menu") && text && dbus_validate_path(text, nullptr)) menuPath = text;
            else if (Same(key, "ItemIsMenu")) item.isMenu = Boolean(value, false);
            else if (Same(key, "ToolTip") && dbus_message_iter_get_arg_type(&value) == DBUS_TYPE_STRUCT) {
                auto fields = Into(value);
                dbus_message_iter_next(&fields);
                dbus_message_iter_next(&fields);
                const char* title = Text(fields);
                dbus_message_iter_next(&fields);
                const char* detail = Text(fields);
                CopyText(view.tooltip, detail && *detail ? detail : title);
            }
        });
        if (view.attention) {
            if (!hasAttention) hasAttention = IconName(attention, attentionPixels);
            if (hasAttention) {
                std::copy(std::begin(attentionPixels), std::end(attentionPixels), view.icon);
                view.hasIcon = true;
            }
        }
        if (!view.hasIcon) view.hasIcon = IconName(name, view.icon);
        if (!view.title[0]) CopyText(view.title, item.bus.c_str());
        item.view = view;
        if ((!item.visible || menuPath != item.menu) && (menuOwner == view.id || layoutOwner == view.id)) CloseMenu();
        item.menu = std::move(menuPath);
        return true;
    }

    void CloseMenu()
    {
        layout.pending.reset();
        layoutOwner = 0;
        layoutDirty = false;
        contextFallback = {};
        menu.clear();
        menuOwner = 0;
        menuNode = 0;
    }

    bool FetchMenu(const Item& item, int32_t node, MenuFetch mode = MenuFetch::Open, const TrayInput* context = nullptr)
    {
        if (item.menu.empty() || item.menu == "/") return false;
        if (layout.pending && layoutOwner == item.view.id && layoutNode == node) {
            if (context) contextFallback = *context;
            return true;
        }
        if (menuOwner != item.view.id) CloseMenu();
        else layout.pending.reset();
        layoutOwner = 0;
        layoutDirty = false;
        contextFallback = {};
        if (mode == MenuFetch::Open) {
            auto prepare = Hold(dbus_message_new_method_call(item.owner.c_str(), item.menu.c_str(), MenuInterface, "AboutToShow"));
            if (prepare && dbus_message_append_args(prepare.get(), DBUS_TYPE_INT32, &node, DBUS_TYPE_INVALID)) {
                dbus_message_set_no_reply(prepare.get(), true);
                Send(std::move(prepare));
            }
        }
        auto msg = Hold(dbus_message_new_method_call(item.owner.c_str(), item.menu.c_str(), MenuInterface, "GetLayout"));
        if (!msg) return false;
        DBusMessageIter append, array;
        dbus_message_iter_init_append(msg.get(), &append);
        const int32_t depth = 1;
        if (!dbus_message_iter_append_basic(&append, DBUS_TYPE_INT32, &node) ||
            !dbus_message_iter_append_basic(&append, DBUS_TYPE_INT32, &depth) ||
            !dbus_message_iter_open_container(&append, DBUS_TYPE_ARRAY, "s", &array) ||
            !dbus_message_iter_close_container(&append, &array) ||
            !StartCall(layout, msg, LayoutTimeout)) return false;
        layoutOwner = item.view.id;
        layoutNode = node;
        if (context) contextFallback = *context;
        return true;
    }

    bool UpdateMenu(const Item& item, int32_t node, const Message& reply)
    {
        DBusMessageIter output{};
        if (!reply || dbus_message_get_type(reply.get()) != DBUS_MESSAGE_TYPE_METHOD_RETURN ||
            !dbus_message_has_signature(reply.get(), "u(ia{sv}av)") ||
            !dbus_message_iter_init(reply.get(), &output) || !dbus_message_iter_next(&output)) return false;
        auto root = Into(output);
        dbus_message_iter_next(&root);
        dbus_message_iter_next(&root);
        std::vector<ChromeTrayMenuRow> rows;
        if (node) {
            ChromeTrayMenuRow back{};
            back.enabled = true;
            back.id = MenuBack;
            CopyText(back.label, "Back");
            rows.push_back(back);
        }
        for (auto child = Into(root); dbus_message_iter_get_arg_type(&child) == DBUS_TYPE_VARIANT && rows.size() < TrayMenuLimit;
             dbus_message_iter_next(&child)) {
            auto v = Into(child);
            if (dbus_message_iter_get_arg_type(&v) != DBUS_TYPE_STRUCT) continue;
            auto fields = Into(v);
            if (dbus_message_iter_get_arg_type(&fields) != DBUS_TYPE_INT32) continue;
            ChromeTrayMenuRow row{};
            row.id = Number(fields);
            row.enabled = true;
            bool visible = true;
            dbus_message_iter_next(&fields);
            Properties(fields, [&](const char* key, DBusMessageIter value) {
                if (Same(key, "label")) CopyText(row.label, Text(value));
                else if (Same(key, "type")) row.separator = Same(Text(value), "separator");
                else if (Same(key, "enabled")) row.enabled = Boolean(value, true);
                else if (Same(key, "visible")) visible = Boolean(value, true);
                else if (Same(key, "children-display")) row.submenu = Same(Text(value), "submenu");
            });
            if (!visible || row.id == MenuBack || (!row.label[0] && !row.separator)) continue;
            size_t at = 0;
            for (size_t j = 0; row.label[j]; ++j) if (row.label[j] != '_') row.label[at++] = row.label[j];
            row.label[at] = 0;
            rows.push_back(row);
        }
        if (rows.empty()) return false;
        menuOwner = item.view.id;
        menuNode = node;
        menu = std::move(rows);
        return true;
    }

    void RefreshMenu()
    {
        if (layout.pending && !layout.Ready()) return;
        if (layout.pending) {
            auto reply = layout.TakeReply();
            const auto item = std::find_if(items.begin(), items.end(), [&](const auto& i) {
                return i.view.id == layoutOwner && i.visible;
            });
            const auto fallback = contextFallback;
            const int32_t node = layoutNode;
            layoutOwner = 0;
            contextFallback = {};
            if (item == items.end() || !UpdateMenu(*item, node, reply)) {
                CloseMenu();
                if (item != items.end() && fallback.owner) ItemAction(*item, "ContextMenu", fallback);
                return;
            }
        }
        if (!layoutDirty) return;
        layoutDirty = false;
        const auto item = std::find_if(items.begin(), items.end(), [&](const auto& i) {
            return i.view.id == menuOwner && i.visible;
        });
        if (item == items.end() || !FetchMenu(*item, menuNode, MenuFetch::Refresh)) CloseMenu();
    }

    void ItemAction(Item& item, const char* member, const TrayInput& event)
    {
        if (item.isMenu && (event.kind == TrayInputKind::Activate || event.kind == TrayInputKind::ActivateWithoutMenu)) {
            if (event.kind == TrayInputKind::Activate) FetchMenu(item, 0);
            return;
        }
        auto m = Hold(dbus_message_new_method_call(item.owner.c_str(), item.path.c_str(), ItemInterface, member));
        if (!m) return;
        if (event.kind == TrayInputKind::Scroll) {
            const char* orientation = "vertical";
            dbus_message_append_args(m.get(), DBUS_TYPE_INT32, &event.argument, DBUS_TYPE_STRING, &orientation, DBUS_TYPE_INVALID);
        } else dbus_message_append_args(m.get(), DBUS_TYPE_INT32, &event.x, DBUS_TYPE_INT32, &event.y, DBUS_TYPE_INVALID);
        if (event.kind == TrayInputKind::Activate) {
            if (item.activation) return;
            DBusPendingCall* pending = nullptr;
            if (dbus_connection_send_with_reply(bus, m.get(), &pending, 2000) && pending)
                item.activation.reset(pending);
            else FetchMenu(item, 0);
            return;
        }
        dbus_message_set_no_reply(m.get(), true);
        Send(std::move(m));
    }

    void FinishActivations()
    {
        for (auto& item : items) {
            if (!item.activation || !dbus_pending_call_get_completed(item.activation.get())) continue;
            auto reply = Hold(dbus_pending_call_steal_reply(item.activation.get()));
            item.activation.reset();
            if (item.visible && (!reply || dbus_message_get_type(reply.get()) != DBUS_MESSAGE_TYPE_METHOD_RETURN))
                FetchMenu(item, 0);
        }
    }

    void MenuSelect(const Item& item, int32_t id, bool pinned)
    {
        const auto it = std::find_if(menu.begin(), menu.end(), [id](const auto& row) { return row.id == id; });
        if (menuOwner != item.view.id || it == menu.end() || !it->enabled || it->separator ||
            (layout.pending && layoutNode != menuNode)) return;
        if (it->submenu || id == MenuBack) {
            if (!FetchMenu(item, id == MenuBack ? 0 : id) && !pinned) CloseMenu();
            return;
        }
        auto msg = Hold(dbus_message_new_method_call(item.owner.c_str(), item.menu.c_str(), MenuInterface, "Event"));
        if (msg) {
            DBusMessageIter out, data;
            dbus_message_iter_init_append(msg.get(), &out);
            const char* click = "clicked";
            const int32_t zero = 0;
            const uint32_t timestamp = 0;
            dbus_message_iter_append_basic(&out, DBUS_TYPE_INT32, &id);
            dbus_message_iter_append_basic(&out, DBUS_TYPE_STRING, &click);
            dbus_message_iter_open_container(&out, DBUS_TYPE_VARIANT, "i", &data);
            dbus_message_iter_append_basic(&data, DBUS_TYPE_INT32, &zero);
            dbus_message_iter_close_container(&out, &data);
            dbus_message_iter_append_basic(&out, DBUS_TYPE_UINT32, &timestamp);
            dbus_message_set_no_reply(msg.get(), true);
            Send(std::move(msg));
        }
        if (!pinned) CloseMenu();
    }

    void Remember(const Notice& notice)
    {
        const auto old = std::find_if(history.begin(), history.end(), [&](const auto& n) {
            return n.id == notice.view.id;
        });
        if (old != history.end()) history.erase(old);
        if (history.size() == NoticeHistoryLimit) history.pop_back();
        HistoryRow row{};
        row.id = notice.view.id;
        CopyText(row.item.app, notice.view.app);
        CopyText(row.item.title, notice.view.title);
        row.item.tick = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count();
        history.insert(history.begin(), row);
    }

    void Closed(const Notice& notice, uint32_t reason, bool acted = false)
    {
        for (auto& row : history) if (row.id == notice.view.id) {
            row.item.state = acted ? NoticeHistoryState::Acted : reason == 1 ? NoticeHistoryState::Expired :
                reason == 2 ? NoticeHistoryState::Dismissed : NoticeHistoryState::Closed;
            break;
        }
        auto msg = Hold(dbus_message_new_signal(NotificationsPath, Notifications, "NotificationClosed"));
        if (msg && dbus_message_set_destination(msg.get(), notice.owner.c_str()) &&
            dbus_message_append_args(msg.get(), DBUS_TYPE_UINT32, &notice.view.id, DBUS_TYPE_UINT32, &reason, DBUS_TYPE_INVALID))
            Send(std::move(msg));
    }

    void CloseNotice(uint32_t id, uint32_t reason, const char* owner = nullptr, bool acted = false)
    {
        for (auto it = notices.begin(); it != notices.end(); ++it) {
            if (it->view.id != id || (owner && it->owner != owner)) continue;
            Closed(*it, reason, acted);
            notices.erase(it);
            return;
        }
    }

    bool Notify(DBusMessage* m)
    {
        const char* sender = dbus_message_get_sender(m);
        DBusMessageIter fields;
        if (!sender || !dbus_message_has_signature(m, "susssasa{sv}i") || !dbus_message_iter_init(m, &fields)) {
            Error(m, "Invalid Notify arguments");
            return true;
        }
        Notice notice;
        notice.owner = sender;
        CopyText(notice.view.app, Text(fields));
        dbus_message_iter_next(&fields);
        uint32_t replace;
        dbus_message_iter_get_basic(&fields, &replace);
        dbus_message_iter_next(&fields); // app_icon
        dbus_message_iter_next(&fields);
        CopyText(notice.view.title, Text(fields));
        dbus_message_iter_next(&fields);
        CopyText(notice.view.body, Text(fields));
        dbus_message_iter_next(&fields);
        for (auto a = Into(fields); Text(a) && notice.view.actionCount < NoticeActionLimit;) {
            const char* key = Text(a);
            if (!dbus_message_iter_next(&a)) break;
            const char* label = Text(a);
            if (label && *label && *key && std::strlen(key) < 128) {
                const unsigned n = notice.view.actionCount++;
                notice.keys[n] = key;
                CopyText(notice.view.actions[n], label);
            }
            dbus_message_iter_next(&a);
        }
        dbus_message_iter_next(&fields);
        for (auto hint = Into(fields); dbus_message_iter_get_arg_type(&hint) == DBUS_TYPE_DICT_ENTRY;
             dbus_message_iter_next(&hint)) {
            auto pair = Into(hint);
            if (!Same("urgency", Text(pair)) || !dbus_message_iter_next(&pair)) continue;
            auto value = Into(pair);
            if (dbus_message_iter_get_arg_type(&value) != DBUS_TYPE_BYTE) continue;
            uint8_t urgency{};
            dbus_message_iter_get_basic(&value, &urgency);
            if (urgency == 2) notice.severity = SystemNoticeSeverity::Critical;
        }
        dbus_message_iter_next(&fields);
        const auto timeout = Number(fields);
        notice.deadline = timeout == 0 || (timeout < 0 && notice.severity == SystemNoticeSeverity::Critical)
            ? Clock::time_point::max() : Clock::now() + std::chrono::milliseconds(timeout < 0 ? 6000 : timeout);
        if (!notice.view.app[0]) CopyText(notice.view.app, "Application");
        if (!notice.view.title[0]) CopyText(notice.view.title, "Notification");
        auto it = std::find_if(notices.begin(), notices.end(), [&](const auto& n) {
            return n.view.id == replace && n.owner == sender;
        });
        const uint32_t id = notice.view.id = it == notices.end() ? Id() : replace;
        notice.revision = Id();
        Remember(notice);
        if (it == notices.end()) {
            if (notices.size() == NoticeStorage) {
                Closed(notices.front(), 4);
                notices.erase(notices.begin());
            }
            notices.push_back(std::move(notice));
        } else *it = std::move(notice);
        auto reply = Hold(dbus_message_new_method_return(m));
        if (reply && dbus_message_append_args(reply.get(), DBUS_TYPE_UINT32, &id, DBUS_TYPE_INVALID))
            Send(std::move(reply));
        return true;
    }

    bool NotifyMethod(DBusMessage* m)
    {
        if (dbus_message_is_method_call(m, Notifications, "Notify")) return Notify(m);
        if (dbus_message_is_method_call(m, DBUS_INTERFACE_INTROSPECTABLE, "Introspect")) {
            static constexpr const char* xml =
                "<node><interface name='org.freedesktop.Notifications'>"
                "<method name='Notify'><arg type='s' direction='in'/><arg type='u' direction='in'/>"
                "<arg type='s' direction='in'/><arg type='s' direction='in'/><arg type='s' direction='in'/>"
                "<arg type='as' direction='in'/><arg type='a{sv}' direction='in'/><arg type='i' direction='in'/>"
                "<arg type='u' direction='out'/></method>"
                "<method name='CloseNotification'><arg type='u' direction='in'/></method>"
                "<method name='GetCapabilities'><arg type='as' direction='out'/></method>"
                "<method name='GetServerInformation'><arg type='s' direction='out'/><arg type='s' direction='out'/>"
                "<arg type='s' direction='out'/><arg type='s' direction='out'/></method>"
                "<signal name='NotificationClosed'><arg type='u'/><arg type='u'/></signal>"
                "<signal name='ActionInvoked'><arg type='u'/><arg type='s'/></signal>"
                "</interface></node>";
            auto reply = Hold(dbus_message_new_method_return(m));
            if (reply && dbus_message_append_args(reply.get(), DBUS_TYPE_STRING, &xml, DBUS_TYPE_INVALID))
                Send(std::move(reply));
            return true;
        }
        if (dbus_message_is_method_call(m, Notifications, "CloseNotification")) {
            uint32_t id;
            if (!dbus_message_get_args(m, nullptr, DBUS_TYPE_UINT32, &id, DBUS_TYPE_INVALID)) Error(m, "Expected notification id");
            else { CloseNotice(id, 3, dbus_message_get_sender(m)); Empty(m); }
            return true;
        }
        if (dbus_message_is_method_call(m, Notifications, "GetCapabilities")) {
            auto reply = Hold(dbus_message_new_method_return(m));
            if (reply) {
                DBusMessageIter out, array;
                dbus_message_iter_init_append(reply.get(), &out);
                dbus_message_iter_open_container(&out, DBUS_TYPE_ARRAY, "s", &array);
                for (const char* name : {"body", "actions"})
                    dbus_message_iter_append_basic(&array, DBUS_TYPE_STRING, &name);
                dbus_message_iter_close_container(&out, &array);
                Send(std::move(reply));
            }
            return true;
        }
        if (dbus_message_is_method_call(m, Notifications, "GetServerInformation")) {
            auto reply = Hold(dbus_message_new_method_return(m));
            const char* name = "Clearwater", *vendor = "Brook", *version = "1", *spec = "1.2";
            if (reply && dbus_message_append_args(reply.get(), DBUS_TYPE_STRING, &name, DBUS_TYPE_STRING, &vendor,
                                                  DBUS_TYPE_STRING, &version, DBUS_TYPE_STRING, &spec, DBUS_TYPE_INVALID))
                Send(std::move(reply));
            return true;
        }
        return false;
    }

    static bool IsPlayer(const char* name)
    {
        return name && std::strncmp(name, MprisPrefix, sizeof(MprisPrefix) - 1) == 0 && name[sizeof(MprisPrefix) - 1];
    }
    void PlayerAppeared(const char* name)
    {
        const auto it = std::find(players.begin(), players.end(), name);
        if (it != players.end()) players.erase(it);
        if (players.size() == MprisPlayerLimit) players.erase(players.begin());
        players.emplace_back(name);
    }
    void PlayerGone(const char* name)
    {
        const auto it = std::find(players.begin(), players.end(), name);
        if (it != players.end()) players.erase(it);
    }
    void ListPlayers()
    {
        auto reply = Request(Hold(dbus_message_new_method_call(DBUS_SERVICE_DBUS, DBUS_PATH_DBUS,
                                                               DBUS_INTERFACE_DBUS, "ListNames")));
        DBusMessageIter iter, names;
        if (!reply || !dbus_message_iter_init(reply.get(), &iter) ||
            dbus_message_iter_get_arg_type(&iter) != DBUS_TYPE_ARRAY) return;
        dbus_message_iter_recurse(&iter, &names);
        for (; dbus_message_iter_get_arg_type(&names) == DBUS_TYPE_STRING; dbus_message_iter_next(&names)) {
            const char* name = nullptr;
            dbus_message_iter_get_basic(&names, &name);
            if (IsPlayer(name)) PlayerAppeared(name);
        }
    }
    std::string PlaybackStatus(const std::string& player)
    {
        auto request = Hold(dbus_message_new_method_call(player.c_str(), MprisPath, DBUS_INTERFACE_PROPERTIES, "Get"));
        const char* interface = MprisPlayer, *property = "PlaybackStatus";
        if (!request || !dbus_message_append_args(request.get(), DBUS_TYPE_STRING, &interface,
                                                  DBUS_TYPE_STRING, &property, DBUS_TYPE_INVALID)) return {};
        auto reply = Request(std::move(request));
        DBusMessageIter iter;
        if (!reply || dbus_message_get_type(reply.get()) != DBUS_MESSAGE_TYPE_METHOD_RETURN ||
            !dbus_message_iter_init(reply.get(), &iter) ||
            dbus_message_iter_get_arg_type(&iter) != DBUS_TYPE_VARIANT) return {};
        const char* value = Text(Into(iter));
        return value ? value : "";
    }
    // Media keys: the playing player, else a paused one, else the most
    // recently started (as GNOME and KDE do).
    void MediaKey(int32_t code)
    {
        const char* method = code == 164 ? "PlayPause" : code == 163 ? "Next" : code == 165 ? "Previous" :
                             code == 166 ? "Stop" : nullptr;
        if (!method || players.empty()) return;
        const std::string* target = nullptr;
        const std::string* paused = nullptr;
        for (auto it = players.rbegin(); it != players.rend() && !target; ++it) {
            const auto state = PlaybackStatus(*it);
            if (state == "Playing") target = &*it;
            else if (state == "Paused" && !paused) paused = &*it;
        }
        if (!target) target = paused ? paused : &players.back();
        auto call = Hold(dbus_message_new_method_call(target->c_str(), MprisPath, MprisPlayer, method));
        if (!call) return;
        dbus_message_set_no_reply(call.get(), true);
        std::fprintf(stderr, "CLEARWATER_MPRIS %s -> %s\n", method, target->c_str());
        Send(std::move(call));
    }
    Message OwnerRequest(const std::string& name)
    {
        auto call = Hold(dbus_message_new_method_call(DBUS_SERVICE_DBUS, DBUS_PATH_DBUS, DBUS_INTERFACE_DBUS, "GetNameOwner"));
        const char* value = name.c_str();
        if (!call || !dbus_message_append_args(call.get(), DBUS_TYPE_STRING, &value, DBUS_TYPE_INVALID)) return Hold(nullptr);
        return call;
    }
    Message PropertyRequest(const std::string& owner, const char* iface, const char* property = nullptr)
    {
        auto call = Hold(dbus_message_new_method_call(owner.c_str(), MprisPath, DBUS_INTERFACE_PROPERTIES, property ? "Get" : "GetAll"));
        if (!call) return call;
        const bool ok = property ? dbus_message_append_args(call.get(), DBUS_TYPE_STRING, &iface, DBUS_TYPE_STRING, &property, DBUS_TYPE_INVALID)
                                 : dbus_message_append_args(call.get(), DBUS_TYPE_STRING, &iface, DBUS_TYPE_INVALID);
        return ok ? std::move(call) : Hold(nullptr);
    }
    void ResetPanelScan()
    {
        candidate = fallback = {};
        panelScanNames.clear();
        panelCall.pending.reset();
        panelStage = PanelStage::Idle;
    }
    void ClearPanel()
    {
        if (displayed.view.generation && panel.clear) panel.clear();
        displayed = {};
        ResetPanelScan();
        panelActionCall.pending.reset();
        panelDirty = false;
    }
    bool PanelRequest(PanelStage stage, Message request)
    {
        if (!StartCall(panelCall, request, std::chrono::milliseconds(200))) {
            ClearPanel();
            return false;
        }
        panelStage = stage;
        return true;
    }
    void ScanPanelPlayer()
    {
        if (scanIndex) {
            candidate = {};
            candidate.name = panelScanNames[--scanIndex];
            PanelRequest(PanelStage::Owner, OwnerRequest(candidate.name));
        } else if (!fallback.owner.empty()) {
            candidate = std::move(fallback);
            PanelRequest(PanelStage::Raise, PropertyRequest(candidate.owner, "org.mpris.MediaPlayer2", "CanRaise"));
        } else ClearPanel();
    }
    void RefreshPanel()
    {
        if (!panel.enabled || !panel.publish || !panelGeneration) return;
        if (players.empty()) {
            if (displayed.view.generation || panelStage != PanelStage::Idle) ClearPanel();
            panelEnabled = false;
            return;
        }
        const auto now = Clock::now();
        if (now >= panelCheckAfter) {
            const bool available = panel.enabled();
            panelCheckAfter = now + std::chrono::milliseconds(250);
            if (panelEnabled != available) {
                panelEnabled = available;
                if (available) panelAfter = now;
                else ClearPanel();
            }
        }
        if (!panelEnabled) return;
        if (panelActionCall.Ready()) {
            auto reply = panelActionCall.TakeReply();
            const auto action = MediaPanelAction(panelAction.argument);
            if (panel.enabled() && panelAction.owner == displayed.view.generation && MediaActionAllowed(displayed.view, action) &&
                NameOwner(reply) == displayed.owner && !displayed.owner.empty()) {
                const char* method = action == MediaPanelAction::Previous ? "Previous" :
                                     action == MediaPanelAction::Toggle ? "PlayPause" :
                                     action == MediaPanelAction::Next ? "Next" : "Raise";
                auto call = Hold(dbus_message_new_method_call(displayed.owner.c_str(), MprisPath,
                    action == MediaPanelAction::Raise ? "org.mpris.MediaPlayer2" : MprisPlayer, method));
                if (call) { dbus_message_set_no_reply(call.get(), true); Send(std::move(call)); }
            }
        }
        if (panelStage == PanelStage::Idle) {
            if (now < panelAfter || now < panelScanNotBefore) return;
            panelAfter = now + std::chrono::seconds(1);
            panelScanNotBefore = now + std::chrono::milliseconds(250);
            panelDirty = false;
            panelScanNames = players;
            scanIndex = panelScanNames.size();
            fallback = {};
            ScanPanelPlayer();
            return;
        }
        if (!panelCall.Ready()) return;
        auto reply = panelCall.TakeReply();
        switch (panelStage) {
        case PanelStage::Owner:
            candidate.owner = NameOwner(reply);
            if (candidate.owner.empty()) ScanPanelPlayer();
            else {
                if (panelOwners.size() < MprisPlayerLimit &&
                    std::find(panelOwners.begin(), panelOwners.end(), candidate.owner) == panelOwners.end())
                    panelOwners.push_back(candidate.owner);
                PanelRequest(PanelStage::Properties, PropertyRequest(candidate.owner, MprisPlayer));
            }
            break;
        case PanelStage::Properties:
            if (PanelProperties(reply, candidate)) {
                if (candidate.status == 2) {
                    PanelRequest(PanelStage::Raise, PropertyRequest(candidate.owner, "org.mpris.MediaPlayer2", "CanRaise"));
                    break;
                }
                if (fallback.owner.empty() || candidate.status > fallback.status) fallback = candidate;
            }
            ScanPanelPlayer();
            break;
        case PanelStage::Raise:
            if (ReplyFrom(reply, candidate.owner.c_str(), "v")) {
                DBusMessageIter iter;
                dbus_message_iter_init(reply.get(), &iter);
                if (Boolean(Into(iter))) candidate.view.flags |= MediaRaise;
            }
            if (candidate.track.empty()) PanelRequest(PanelStage::Confirm, OwnerRequest(candidate.name));
            else PanelRequest(PanelStage::Artwork, PropertyRequest(candidate.owner, "org.brook.MediaPanel1", "Artwork"));
            break;
        case PanelStage::Artwork:
            ReadMediaPanelArt(reply.get(), candidate.owner.c_str(), candidate.track.c_str(), candidate.view);
            PanelRequest(PanelStage::Confirm, OwnerRequest(candidate.name));
            break;
        case PanelStage::Confirm:
            if (NameOwner(reply) == candidate.owner && !candidate.owner.empty()) {
                candidate.view.version = MediaPanelVersion;
                candidate.view.generation = displayed.view.generation;
                if (candidate.owner != displayed.owner || candidate.name != displayed.name || candidate.track != displayed.track ||
                    std::memcmp(&candidate.view, &displayed.view, sizeof(candidate.view))) {
                    // Never wrap a generation within the tray-child lifetime.
                    if (*panelGeneration == UINT32_MAX) { ClearPanel(); return; }
                    candidate.view.generation = ++*panelGeneration;
                }
                // Heartbeat re-adopts an unchanged panel after lock/disable.
                // The kernel accepts at most four publications per second.
                if (panel.enabled() && panel.publish(candidate.view)) displayed = std::move(candidate);
                else ClearPanel();
                panelStage = PanelStage::Idle;
            } else ClearPanel();
            panelAfter = Clock::now() + (panelDirty ? std::chrono::milliseconds(250) : std::chrono::milliseconds(1000));
            break;
        case PanelStage::Idle: break;
        }
    }
    void PanelChanged(DBusMessage* message)
    {
        if (!panelEnabled || !dbus_message_has_path(message, MprisPath) ||
            !dbus_message_has_signature(message, "sa{sv}as")) return;
        const char* sender = dbus_message_get_sender(message);
        if (!sender || (displayed.owner != sender &&
            std::find(panelOwners.begin(), panelOwners.end(), sender) == panelOwners.end())) return;
        DBusMessageIter iter;
        dbus_message_iter_init(message, &iter);
        if (!Same(Text(iter), MprisPlayer) && !Same(Text(iter), "org.mpris.MediaPlayer2")) return;
        const auto relevant = [](const char* name) {
            for (const char* key : {"PlaybackStatus", "Metadata", "CanControl", "CanPlay", "CanPause", "CanGoNext", "CanGoPrevious", "CanRaise"})
                if (Same(name, key)) return true;
            return false;
        };
        bool changed = false;
        dbus_message_iter_next(&iter);
        auto changes = Into(iter);
        for (unsigned n = 0; dbus_message_iter_get_arg_type(&changes) == DBUS_TYPE_DICT_ENTRY && n < 64;
             ++n, dbus_message_iter_next(&changes)) changed |= relevant(Text(Into(changes)));
        dbus_message_iter_next(&iter);
        auto invalidated = Into(iter);
        for (unsigned n = 0; dbus_message_iter_get_arg_type(&invalidated) == DBUS_TYPE_STRING && n < 64;
             ++n, dbus_message_iter_next(&invalidated)) changed |= relevant(Text(invalidated));
        if (changed) {
            panelDirty = true;
            panelAfter = std::min(panelAfter, Clock::now() + std::chrono::milliseconds(250));
        }
    }
    void PanelInput(const TrayInput& input)
    {
        if (!panel.enabled || !panel.enabled() || panelActionCall.pending || !input.owner ||
            input.owner != displayed.view.generation || input.x || input.y || displayed.owner.empty() ||
            !MediaActionAllowed(displayed.view, MediaPanelAction(input.argument))) return;
        if (StartCall(panelActionCall, OwnerRequest(displayed.name), std::chrono::milliseconds(200))) panelAction = input;
    }
    void PublishPlayers(MediaPlayersPublish publish)
    {
        const unsigned count = static_cast<unsigned>(players.size());
        if (!publish || count == publishedPlayers) return;
        publish(count);
        publishedPlayers = count;
    }

    void Input(const TrayInput& e)
    {
        if (e.kind == TrayInputKind::MediaKey) { MediaKey(e.argument); return; }
        if (e.kind == TrayInputKind::MediaPanelAction) { PanelInput(e); return; }
        if (!menuOwner && layoutOwner && e.owner != layoutOwner) CloseMenu();
        if (e.kind == TrayInputKind::NoticeAction || e.kind == TrayInputKind::CloseNotice) {
            const auto shown = std::find_if(notices.begin(), notices.end(), [&](const Notice& n) {
                return n.view.id == e.owner && uint32_t(e.x) == n.revision;
            });
            if (shown == notices.end()) return;
            if (e.kind == TrayInputKind::NoticeAction) {
                const auto& n = *shown;
                if (e.argument < 0 || static_cast<uint32_t>(e.argument) >= n.view.actionCount) return;
                const char* key = n.keys[e.argument].c_str();
                auto msg = Hold(dbus_message_new_signal(NotificationsPath, Notifications, "ActionInvoked"));
                if (msg && dbus_message_set_destination(msg.get(), n.owner.c_str()) &&
                    dbus_message_append_args(msg.get(), DBUS_TYPE_UINT32, &e.owner, DBUS_TYPE_STRING, &key, DBUS_TYPE_INVALID))
                    Send(std::move(msg));
            }
            CloseNotice(e.owner, 2, nullptr, e.kind == TrayInputKind::NoticeAction);
            return;
        }
        const auto item = std::find_if(items.begin(), items.end(), [&](const auto& i) { return i.view.id == e.owner && i.visible; });
        if (item == items.end()) return;
        switch (e.kind) {
        case TrayInputKind::Activate:
        case TrayInputKind::ActivateWithoutMenu: ItemAction(*item, "Activate", e); break;
        case TrayInputKind::Context:
            item->activation.reset();
            if (!FetchMenu(*item, 0, MenuFetch::Open, &e)) ItemAction(*item, "ContextMenu", e);
            break;
        case TrayInputKind::Scroll: ItemAction(*item, "Scroll", e); break;
        case TrayInputKind::MenuSelect:
        case TrayInputKind::MenuSelectPinned:
            MenuSelect(*item, e.argument, e.kind == TrayInputKind::MenuSelectPinned);
            break;
        case TrayInputKind::DismissMenu:
            if (menuOwner == e.owner || layoutOwner == e.owner) CloseMenu();
            break;
        default: break;
        }
    }

    bool Publish(TrayPublish publish)
    {
        ChromeTrayState state{};
        for (const auto& item : items) {
            if (item.visible && state.itemCount < TrayItemLimit)
                state.items[state.itemCount++] = item.view;
        }
        if (menuOwner && std::any_of(state.items, state.items + state.itemCount,
                                     [&](const auto& i) { return i.id == menuOwner; })) {
            state.menuOwner = menuOwner;
            state.menuCount = menu.size();
            std::copy(menu.begin(), menu.end(), state.menu);
        }
        for (const auto severity : {SystemNoticeSeverity::Critical, SystemNoticeSeverity::Info})
            for (const auto& notice : notices) {
                if (notice.severity != severity || state.noticeCount == NoticeStackLimit) continue;
                state.notices[state.noticeCount++] = {notice.view, notice.severity, notice.revision};
            }
        if (!notices.empty()) {
            state.notice = notices.front().view;
            state.noticeRevision = notices.front().revision;
        }
        state.historyCount = history.size();
        for (size_t i = 0; i < history.size(); ++i) state.history[i] = history[i].item;
        if (!std::memcmp(&last, &state, sizeof(state))) return true;
        if (!publish(state)) return false;
        last = state;
        return true;
    }

    bool Dispatch(DBusMessage* m)
    {
        if (dbus_message_is_signal(m, DBUS_INTERFACE_DBUS, "NameOwnerChanged") &&
            Same(dbus_message_get_sender(m), DBUS_SERVICE_DBUS)) {
            const char *name, *old, *current;
            if (dbus_message_get_args(m, nullptr, DBUS_TYPE_STRING, &name, DBUS_TYPE_STRING, &old,
                                      DBUS_TYPE_STRING, &current, DBUS_TYPE_INVALID)) {
                if (*name == ':' && *old && !*current) {
                    Remove(old);
                    if (displayed.owner == old) {
                        ClearPanel();
                        panelAfter = Clock::now() + std::chrono::milliseconds(250);
                    }
                }
                if (IsPlayer(name)) {
                    if (*old) panelOwners.erase(std::remove(panelOwners.begin(), panelOwners.end(), old), panelOwners.end());
                    if (*current && panelOwners.size() < MprisPlayerLimit &&
                        std::find(panelOwners.begin(), panelOwners.end(), current) == panelOwners.end()) panelOwners.emplace_back(current);
                    if (displayed.name == name) ClearPanel();
                    // The running scan owns a bounded copy of the names. A
                    // churned list prompts a coalesced rescan without canceling
                    // each in-flight lookup. The final owner check still gates
                    // publication. Departed displayed owners clear immediately.
                    panelDirty = true;
                    panelAfter = std::min(panelAfter, Clock::now() + std::chrono::milliseconds(250));
                    if (*current) PlayerAppeared(name); else PlayerGone(name);
                }
            }
            return true;
        }
        if (dbus_message_get_type(m) == DBUS_MESSAGE_TYPE_SIGNAL) {
            const char* interface = dbus_message_get_interface(m);
            if (dbus_message_is_signal(m, DBUS_INTERFACE_PROPERTIES, "PropertiesChanged")) PanelChanged(m);
            if (Same(interface, ItemInterface) || Same(interface, DBUS_INTERFACE_PROPERTIES))
                for (auto& item : items)
                    if (Same(dbus_message_get_sender(m), item.owner.c_str()) &&
                        Same(dbus_message_get_path(m), item.path.c_str())) item.dirty = true;
            if (dbus_message_is_signal(m, MenuInterface, "LayoutUpdated"))
                for (const auto& item : items)
                    if ((item.view.id == menuOwner || item.view.id == layoutOwner) &&
                        Same(dbus_message_get_sender(m), item.owner.c_str()) &&
                        Same(dbus_message_get_path(m), item.menu.c_str())) layoutDirty = true;
            return false;
        }
        if (dbus_message_has_path(m, WatcherPath)) {
            if (dbus_message_is_method_call(m, Watcher, "RegisterStatusNotifierItem")) return RegisterItem(m);
            if (dbus_message_is_method_call(m, Watcher, "RegisterStatusNotifierHost")) return Empty(m);
            if (dbus_message_is_method_call(m, DBUS_INTERFACE_PROPERTIES, "Get") ||
                dbus_message_is_method_call(m, DBUS_INTERFACE_PROPERTIES, "GetAll")) return WatcherProperties(m);
        }
        if (dbus_message_has_path(m, NotificationsPath)) return NotifyMethod(m);
        return false;
    }
};

DBusHandlerResult Dispatch(DBusConnection*, DBusMessage* message, void* raw)
{
    return static_cast<Session*>(raw)->Dispatch(message) ? DBUS_HANDLER_RESULT_HANDLED : DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
}

} // namespace

int RunSessionServices(TrayPublish publish, TrayReadInput readInput, int parent, MediaPlayersPublish players,
                       MediaPanelCallbacks panel)
{
    uint32_t panelGeneration = 0;
    while (parent == 0 || getppid() == parent) {
        DBusConnection* connection = dbus_bus_get_private(DBUS_BUS_SESSION, nullptr);
        if (!connection) { usleep(250000); continue; }
        dbus_connection_set_exit_on_disconnect(connection, false);
        dbus_connection_set_max_message_size(connection, 1024 * 1024);
        dbus_connection_set_max_received_size(connection, 2 * 1024 * 1024);
        Session service(connection);
        service.panel = panel;
        service.panelGeneration = &panelGeneration;
        if (!dbus_connection_add_filter(connection, Dispatch, &service, nullptr)) {
            dbus_connection_close(connection);
            dbus_connection_unref(connection);
            return 1;
        }
        for (const char* name : {Watcher, "org.kde.StatusNotifierHost-brook", Notifications})
            dbus_bus_request_name(connection, name, DBUS_NAME_FLAG_DO_NOT_QUEUE, nullptr);
        for (const char* rule : {"type='signal',interface='org.freedesktop.DBus',member='NameOwnerChanged'",
                                  "type='signal',interface='org.kde.StatusNotifierItem'",
                                  "type='signal',interface='org.freedesktop.DBus.Properties',member='PropertiesChanged'",
                                  "type='signal',interface='com.canonical.dbusmenu',member='LayoutUpdated'"})
            dbus_bus_add_match(connection, rule, nullptr);
        service.ListPlayers();
        bool stopping = false;
        while (dbus_connection_read_write_dispatch(connection, 50)) {
            if (parent && getppid() != parent) { stopping = true; break; }
            service.RefreshItems();
            service.FinishActivations();
            service.RefreshPanel();
            for (unsigned i = 0; i < 32; ++i) {
                TrayInput input{};
                const int status = readInput(input);
                if (status < 0) { stopping = true; break; }
                if (!status) break;
                service.Input(input);
            }
            service.RefreshMenu();
            for (auto it = service.notices.begin(); it != service.notices.end();) {
                if (it->deadline > Clock::now()) { ++it; continue; }
                service.Closed(*it, 1);
                it = service.notices.erase(it);
            }
            if (stopping || !service.Publish(publish)) { stopping = true; break; }
            service.PublishPlayers(players);
        }
        service.ClearPanel();
        dbus_connection_remove_filter(connection, Dispatch, &service);
        dbus_connection_close(connection);
        dbus_connection_unref(connection);
        if (players) players(0);
        if (stopping || !publish({})) return 0;
        usleep(250000);
    }
    return 0;
}

} // namespace brook
