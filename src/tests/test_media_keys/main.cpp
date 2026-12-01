#include <cstdio>
#include <cstdlib>
#include <vector>
#include <utility>
#include "usb_consumer.h"
#include "usb_boot_keyboard.h"
#include "global_shortcuts.h"
using namespace brook;
#define CHECK(x) do {if(!(x)){std::fprintf(stderr,"FAIL %d: %s\n",__LINE__,#x);std::abort();}} while(0)

static void linuxCodes()
{
    // The values Linux userspace (and XKB keycode = evdev + 8) expects.
    CHECK(SC_MUTE == 113 && SC_VOLUMEDOWN == 114 && SC_VOLUMEUP == 115);
    CHECK(SC_PLAYPAUSE == 164 && SC_NEXTSONG == 163 && SC_PREVIOUSSONG == 165 && SC_STOPCD == 166);
    // No overlap with Brook's synthetic E0 codes or the Super codes.
    for (unsigned i = 0; i < 7; ++i) CHECK(UsbConsumerKeys[i] < SC_EXT_UP || UsbConsumerKeys[i] > SC_EXT_PGDN);
    CHECK(IsVolumeKey(113) && IsVolumeKey(115) && !IsVolumeKey(116) && !IsVolumeKey(SC_PLAYPAUSE));
    CHECK(IsMediaPlayerKey(SC_NEXTSONG) && IsMediaPlayerKey(SC_STOPCD) && !IsMediaPlayerKey(SC_MUTE));
}

static void ps2()
{
    CHECK(Ps2E0MediaKey(0x30) == SC_VOLUMEUP);
    CHECK(Ps2E0MediaKey(0x2E) == SC_VOLUMEDOWN);
    CHECK(Ps2E0MediaKey(0x20) == SC_MUTE);
    CHECK(Ps2E0MediaKey(0x22) == SC_PLAYPAUSE);
    CHECK(Ps2E0MediaKey(0x19) == SC_NEXTSONG);
    CHECK(Ps2E0MediaKey(0x10) == SC_PREVIOUSSONG);
    CHECK(Ps2E0MediaKey(0x24) == SC_STOPCD);
    // Fake shifts and the existing extended keys are not media keys.
    for (uint8_t c : {0x2A, 0x36, 0x48, 0x50, 0x1D, 0x38, 0x5B, 0x00}) CHECK(!Ps2E0MediaKey(c));
}

static void hidUsages()
{
    CHECK(HidConsumerMediaKey(0xE9) == SC_VOLUMEUP && HidConsumerMediaKey(0xEA) == SC_VOLUMEDOWN);
    CHECK(HidConsumerMediaKey(0xE2) == SC_MUTE && HidConsumerMediaKey(0xCD) == SC_PLAYPAUSE);
    CHECK(HidConsumerMediaKey(0xB5) == SC_NEXTSONG && HidConsumerMediaKey(0xB6) == SC_PREVIOUSSONG);
    CHECK(HidConsumerMediaKey(0xB7) == SC_STOPCD && !HidConsumerMediaKey(0x00) && !HidConsumerMediaKey(0x223));
    CHECK(HidKeyboardMediaKey(0x7F) == SC_MUTE && HidKeyboardMediaKey(0x80) == SC_VOLUMEUP &&
          HidKeyboardMediaKey(0x81) == SC_VOLUMEDOWN && !HidKeyboardMediaKey(0x04));
    CHECK(UsbBootScanCode[0x7F] == SC_MUTE && UsbBootScanCode[0x80] == SC_VOLUMEUP && UsbBootScanCode[0x81] == SC_VOLUMEDOWN);
}

using Edges = std::vector<std::pair<uint8_t, bool>>;

static void bootKeyboardVolume()
{
    UsbBootKeyboard k; uint8_t prev[8]{};
    Edges e;
    auto emit = [&](uint8_t sc, bool down, uint8_t) { e.push_back({sc, down}); };
    uint8_t r1[8] = {0, 0, 0x80, 0, 0, 0, 0, 0};
    k.Update(r1, prev, emit);
    uint8_t r0[8] = {};
    k.Update(r0, prev, emit);
    CHECK((e == Edges{{SC_VOLUMEUP, true}, {SC_VOLUMEUP, false}}));
}

// A typical keyboard's second interface: System Control (ID 2) plus a
// Consumer array (ID 3, 16-bit usage 0..0x29C).
static const uint8_t ArrayDescriptor[] = {
    0x05, 0x01, 0x09, 0x80, 0xA1, 0x01, 0x85, 0x02, 0x19, 0x81, 0x29, 0x83, 0x15, 0x00, 0x25, 0x01,
    0x75, 0x01, 0x95, 0x03, 0x81, 0x02, 0x95, 0x05, 0x81, 0x01, 0xC0,
    0x05, 0x0C, 0x09, 0x01, 0xA1, 0x01, 0x85, 0x03, 0x15, 0x00, 0x26, 0x9C, 0x02, 0x19, 0x00,
    0x2A, 0x9C, 0x02, 0x75, 0x10, 0x95, 0x01, 0x81, 0x00, 0xC0,
};
// A bitmap consumer collection without report IDs: seven 1-bit variables.
static const uint8_t BitmapDescriptor[] = {
    0x05, 0x0C, 0x09, 0x01, 0xA1, 0x01, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x07,
    0x09, 0xE9, 0x09, 0xEA, 0x09, 0xE2, 0x09, 0xCD, 0x09, 0xB5, 0x09, 0xB6, 0x09, 0xB7,
    0x81, 0x02, 0x95, 0x01, 0x81, 0x01, 0xC0,
};
// A vendor-only collection (and a FIDO-like one) must not match.
static const uint8_t VendorDescriptor[] = {
    0x06, 0xD0, 0xF1, 0x09, 0x01, 0xA1, 0x01, 0x09, 0x20, 0x15, 0x00, 0x26, 0xFF, 0x00, 0x75, 0x08,
    0x95, 0x40, 0x81, 0x02, 0x09, 0x21, 0x91, 0x02, 0xC0,
};

static void consumerArray()
{
    UsbConsumerLayout l;
    CHECK(UsbConsumerParse(ArrayDescriptor, sizeof(ArrayDescriptor), l));
    CHECK(l.reportIds && l.fieldCount == 2 && l.fields[1].reportId == 3 && l.fields[1].array);
    CHECK(l.fields[1].bitOffset == 0 && l.fields[1].bitSize == 16);
    uint16_t owned = 0, pressed = 0;
    const uint8_t up[] = {3, 0xE9, 0x00}, none[] = {3, 0, 0}, play[] = {3, 0xCD, 0x00}, sys[] = {2, 0x01};
    CHECK(UsbConsumerDecode(l, up, sizeof(up), &owned, &pressed) && pressed == UsbConsumerKeyBit(SC_VOLUMEUP));
    CHECK(owned == 0x7f);
    CHECK(UsbConsumerDecode(l, play, sizeof(play), &owned, &pressed) && pressed == UsbConsumerKeyBit(SC_PLAYPAUSE));
    CHECK(UsbConsumerDecode(l, none, sizeof(none), &owned, &pressed) && !pressed);
    CHECK(UsbConsumerDecode(l, sys, sizeof(sys), &owned, &pressed) && pressed == UsbConsumerKeyBit(116));
    const uint8_t unrelated[] = {3, 0x23, 0x02};  // AC Home (0x223)
    CHECK(UsbConsumerDecode(l, unrelated, sizeof(unrelated), &owned, &pressed) && !pressed);
    const uint8_t outOfRange[] = {3, 0xFF, 0xFF};
    CHECK(UsbConsumerDecode(l, outOfRange, sizeof(outOfRange), &owned, &pressed) && !pressed);
    const uint8_t shortReport[] = {3};
    CHECK(!UsbConsumerDecode(l, shortReport, sizeof(shortReport), &owned, &pressed) && !pressed);

    UsbConsumerState s; Edges e;
    auto emit = [&](uint8_t sc, bool down) { e.push_back({sc, down}); };
    UsbConsumerDecode(l, up, sizeof(up), &owned, &pressed); s.Update(owned, pressed, emit);
    UsbConsumerDecode(l, up, sizeof(up), &owned, &pressed); s.Update(owned, pressed, emit); // repeat report
    UsbConsumerDecode(l, play, sizeof(play), &owned, &pressed); s.Update(owned, pressed, emit);
    UsbConsumerDecode(l, none, sizeof(none), &owned, &pressed); s.Update(owned, pressed, emit);
    CHECK((e == Edges{{SC_VOLUMEUP, true}, {SC_VOLUMEUP, false}, {SC_PLAYPAUSE, true}, {SC_PLAYPAUSE, false}}));
}

static void consumerBitmap()
{
    UsbConsumerLayout l;
    CHECK(UsbConsumerParse(BitmapDescriptor, sizeof(BitmapDescriptor), l));
    CHECK(!l.reportIds && l.fieldCount == 1 && !l.fields[0].array && l.fields[0].count == 7);
    uint16_t owned = 0, pressed = 0;
    const uint8_t a[] = {0x01}, b[] = {0x06}, c[] = {0x78}, z[] = {0x80};
    CHECK(UsbConsumerDecode(l, a, 1, &owned, &pressed) && pressed == UsbConsumerKeyBit(SC_VOLUMEUP));
    CHECK(UsbConsumerDecode(l, b, 1, &owned, &pressed) &&
          pressed == (UsbConsumerKeyBit(SC_VOLUMEDOWN) | UsbConsumerKeyBit(SC_MUTE)));
    CHECK(UsbConsumerDecode(l, c, 1, &owned, &pressed) &&
          pressed == (UsbConsumerKeyBit(SC_PLAYPAUSE) | UsbConsumerKeyBit(SC_NEXTSONG) |
                      UsbConsumerKeyBit(SC_PREVIOUSSONG) | UsbConsumerKeyBit(SC_STOPCD)));
    CHECK(UsbConsumerDecode(l, z, 1, &owned, &pressed) && !pressed);  // padding bit
    UsbConsumerState s; Edges e;
    auto emit = [&](uint8_t sc, bool down) { e.push_back({sc, down}); };
    s.Update(0x7f, UsbConsumerKeyBit(SC_MUTE), emit);
    s.ReleaseAll(emit);  // unplug while held
    CHECK((e == Edges{{SC_MUTE, true}, {SC_MUTE, false}}));
}

static void rejects()
{
    UsbConsumerLayout l;
    CHECK(UsbConsumerParse(VendorDescriptor, sizeof(VendorDescriptor), l) && !l.HasControl());
    CHECK(!UsbConsumerParse(ArrayDescriptor, 5, l));  // truncated mid-item... or no consumer field
    const uint8_t truncated[] = {0x05, 0x0C, 0x26, 0x9C};
    CHECK(!UsbConsumerParse(truncated, sizeof(truncated), l));
    const uint8_t badId[] = {0x05, 0x0C, 0x85, 0x00, 0x09, 0xE9, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02};
    CHECK(!UsbConsumerParse(badId, sizeof(badId), l));
    CHECK(!UsbConsumerParse(nullptr, 4, l));
}

static void findInterface()
{
    // config(9) + iface0 boot kbd + HID + EP81, iface1 3/0/0 + HID(desc 54) + EP82, iface2 vendor.
    const uint8_t config[] = {
        9, 2, 0, 0, 3, 1, 0, 0xA0, 50,
        9, 4, 0, 0, 1, 3, 1, 1, 0, 9, 0x21, 0x11, 1, 0, 1, 0x22, 63, 0, 7, 5, 0x81, 3, 8, 0, 10,
        9, 4, 1, 0, 1, 3, 0, 0, 0, 9, 0x21, 0x11, 1, 0, 1, 0x22, 54, 0, 7, 5, 0x82, 3, 4, 0, 10,
        9, 4, 2, 0, 1, 0xFF, 0, 0, 0, 7, 5, 0x83, 3, 8, 0, 1,
    };
    UsbConsumerInterface i{};
    CHECK(UsbConsumerFindInterface(config, sizeof(config), 0, i));
    CHECK(i.number == 0 && i.subclass == 1 && i.protocol == 1);
    CHECK(UsbConsumerFindInterface(config, sizeof(config), 1, i));
    CHECK(i.number == 1 && i.in == 0x82 && i.packet == 4 && i.interval == 10 && i.descriptorBytes == 54);
    CHECK(!UsbConsumerFindInterface(config, sizeof(config), 2, i));
}

// Logitech 046d:c52b rev 12.10, interface 1. The capture lists the four
// collections separately. Concatenate them as the USB report descriptor.
// https://github.com/libusb/hidapi/discussions/593 (MI_01, Col01 through Col04)
static const uint8_t LogitechReceiver[] = {
    0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, 0x09, 0x01, 0xa1, 0x00,
    0x85, 0x02, 0x05, 0x09, 0x19, 0x01, 0x29, 0x10, 0x15, 0x00,
    0x25, 0x01, 0x75, 0x01, 0x95, 0x10, 0x81, 0x02, 0x05, 0x01,
    0x09, 0x30, 0x09, 0x31, 0x16, 0x01, 0xf8, 0x26, 0xff, 0x07,
    0x75, 0x0c, 0x95, 0x02, 0x81, 0x06, 0x09, 0x38, 0x15, 0x81,
    0x25, 0x7f, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06, 0x05, 0x0c,
    0x0a, 0x38, 0x02, 0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95,
    0x01, 0x81, 0x06, 0xc0, 0xc0,
    0x05, 0x0c, 0x09, 0x01, 0xa1, 0x01, 0x85, 0x03, 0x19, 0x01,
    0x2a, 0xff, 0x02, 0x15, 0x01, 0x26, 0xff, 0x02, 0x75, 0x10,
    0x95, 0x02, 0x81, 0x00, 0xc0,
    0x05, 0x01, 0x09, 0x80, 0xa1, 0x01, 0x85, 0x04, 0x09, 0x82,
    0x09, 0x81, 0x09, 0x83, 0x15, 0x01, 0x25, 0x03, 0x75, 0x02,
    0x95, 0x01, 0x81, 0x00, 0x75, 0x06, 0x95, 0x01, 0x81, 0x03, 0xc0,
    0x06, 0xbc, 0xff, 0x09, 0x88, 0xa1, 0x01, 0x85, 0x08, 0x19,
    0x01, 0x29, 0xff, 0x15, 0x01, 0x26, 0xff, 0x00, 0x75, 0x08,
    0x95, 0x01, 0x81, 0x00, 0xc0,
};

static void mixedReceiver()
{
    UsbConsumerLayout l{};
    CHECK(UsbConsumerParse(LogitechReceiver, sizeof(LogitechReceiver), l));
    CHECK(l.pointer && l.HasControl() && l.ParsedReportProtocol() && l.reportCount == 4);
    UsbHidDecoded d{};
    const uint8_t pointer[] = {2, 0x1b, 0x80, 0xD4, 0xEF, 0x12, 0xFE, 3};
    CHECK(UsbHidDecode(l, pointer, sizeof(pointer), d));
    CHECK(d.pointer && !d.owned && d.dx == -44 && d.dy == 302 && d.wheel == -2 && d.pan == 3);
    CHECK(d.buttons == 0x1b && d.buttonMask == 0x1f);
    CHECK(!UsbHidDecode(l, pointer, sizeof(pointer) - 1, d));
    const uint8_t volume[] = {3, 0xE9, 0, 0xEA, 0};
    CHECK(UsbHidDecode(l, volume, sizeof(volume), d));
    CHECK(!d.pointer && d.pressed == (UsbConsumerKeyBit(SC_VOLUMEUP) | UsbConsumerKeyBit(SC_VOLUMEDOWN)));
    const uint8_t sleep[] = {4, 1}, systemRelease[] = {4, 0}, vendor[] = {8, 9};
    CHECK(UsbHidDecode(l, sleep, sizeof(sleep), d) && d.pressed == UsbConsumerKeyBit(142));
    CHECK(UsbHidDecode(l, systemRelease, sizeof(systemRelease), d) && !d.pressed);
    CHECK(!UsbHidDecode(l, vendor, sizeof(vendor), d));
}

static void navigationMouse()
{
    // One application collection, no report IDs. The boot-format axes are
    // followed by Consumer AC Pan, which needs the report protocol.
    const uint8_t descriptor[] = {
        0x05, 0x01, 0x09, 0x02, 0xa1, 0x01,
        0x05, 0x09, 0x19, 0x01, 0x29, 0x05, 0x15, 0x00, 0x25, 0x01,
        0x75, 0x01, 0x95, 0x05, 0x81, 0x02, 0x75, 0x03, 0x95, 0x01, 0x81, 0x03,
        0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x15, 0x81, 0x25, 0x7f,
        0x75, 0x08, 0x95, 0x02, 0x81, 0x06,
        0x05, 0x0c, 0x0a, 0x38, 0x02, 0x95, 0x01, 0x81, 0x06, 0xc0,
    };
    UsbConsumerLayout layout{};
    CHECK(UsbConsumerParse(descriptor, sizeof(descriptor), layout));
    CHECK(layout.pointer && layout.collections == 1 && !layout.reportIds && !layout.HasControl());
    CHECK(layout.ParsedReportProtocol());
    UsbHidDecoded decoded{};
    const uint8_t press[] = {MOUSE_BTN_SIDE | MOUSE_BTN_EXTRA, 3, 0, 0xfe};
    CHECK(UsbHidDecode(layout, press, sizeof(press), decoded));
    CHECK(decoded.buttons == (MOUSE_BTN_SIDE | MOUSE_BTN_EXTRA) && decoded.buttonMask == 0x1f);
    CHECK(decoded.dx == 3 && decoded.dy == 0 && decoded.pan == -2);
    const uint8_t release[] = {0, 0, 0, 1};
    CHECK(UsbHidDecode(layout, release, sizeof(release), decoded));
    CHECK(decoded.buttons == 0 && decoded.buttonMask == 0x1f && decoded.pan == 1);
}

static void shortcuts()
{
    using Action = GlobalShortcutAction;
    GlobalShortcuts s; GlobalShortcutContext c{};
    auto r = s.Key(true, SC_VOLUMEUP, 0, c);
    CHECK(!r.deliver && r.action == Action::VolumeUp);
    r = s.Key(true, SC_VOLUMEUP, 0, c);  // auto-repeat keeps stepping
    CHECK(!r.deliver && r.action == Action::VolumeUp);
    r = s.Key(false, SC_VOLUMEUP, 0, c);
    CHECK(!r.deliver && r.action == Action::None);
    r = s.Key(true, SC_VOLUMEDOWN, 0, c); CHECK(!r.deliver && r.action == Action::VolumeDown);
    CHECK(!s.Key(false, SC_VOLUMEDOWN, 0, c).deliver);
    r = s.Key(true, SC_MUTE, 0, c); CHECK(!r.deliver && r.action == Action::VolumeMute);
    r = s.Key(true, SC_MUTE, 0, c); CHECK(!r.deliver && r.action == Action::None);  // held: one toggle
    CHECK(!s.Key(false, SC_MUTE, 0, c).deliver);
    // Volume keys work while the launcher owns the keyboard, and with Super held.
    c.launcherVisible = true;
    r = s.Key(true, SC_VOLUMEDOWN, 0, c); CHECK(!r.deliver && r.action == Action::VolumeDown);
    CHECK(!s.Key(false, SC_VOLUMEDOWN, 0, c).deliver);
    c = {};
    CHECK(!s.Key(true, SC_LSUPER, INPUT_MOD_SUPER, c).deliver);
    r = s.Key(true, SC_VOLUMEUP, INPUT_MOD_SUPER, c); CHECK(!r.deliver && r.action == Action::VolumeUp);
    CHECK(!s.Key(false, SC_VOLUMEUP, INPUT_MOD_SUPER, c).deliver);
    CHECK(s.Key(false, SC_LSUPER, 0, c).action == Action::None);  // a chord, not a tap
    // Media player keys reach the focused client (and its release too).
    r = s.Key(true, SC_PLAYPAUSE, 0, c); CHECK(r.deliver && r.action == Action::None);
    CHECK(s.Key(false, SC_PLAYPAUSE, 0, c).deliver);
}

int main()
{
    linuxCodes(); ps2(); hidUsages(); bootKeyboardVolume(); consumerArray(); consumerBitmap(); rejects();
    findInterface(); mixedReceiver(); navigationMouse(); shortcuts();
    std::puts("test_media_keys OK");
    return 0;
}
