#include "../../kernel/src/keyboard_layout.h"
#include "../../kernel/src/cursor_composition.h"
#include "../../kernel/src/desktop_pointer_motion.h"

#include <cassert>
#include <initializer_list>

int main()
{
    using namespace brook;
    for (const auto layout : {BROOK_KEYBOARD_US, BROOK_KEYBOARD_GB}) {
        assert(KeyboardCodepoint(layout, 0x02, INPUT_MOD_CAPSLOCK) == '1');
        assert(KeyboardCodepoint(layout, 0x02, INPUT_MOD_CAPSLOCK | INPUT_MOD_LSHIFT) == '!');
        assert(KeyboardCodepoint(layout, 0x1e, INPUT_MOD_CAPSLOCK) == 'A');
        assert(KeyboardCodepoint(layout, 0x1e, INPUT_MOD_CAPSLOCK | INPUT_MOD_LSHIFT) == 'a');
    }
    assert(KeyboardCodepoint(BROOK_KEYBOARD_US, 0x03, INPUT_MOD_RSHIFT) == '@');
    assert(KeyboardCodepoint(BROOK_KEYBOARD_GB, 0x03, INPUT_MOD_RSHIFT) == '"');
    assert(KeyboardCodepoint(BROOK_KEYBOARD_GB, 0x04, INPUT_MOD_LSHIFT) == 0x00a3);
    assert(KeyboardCodepoint(BROOK_KEYBOARD_GB, 0x28, INPUT_MOD_LSHIFT) == '@');
    assert(KeyboardCodepoint(BROOK_KEYBOARD_GB, 0x2b, 0) == '#');
    assert(KeyboardCodepoint(BROOK_KEYBOARD_GB, 0x2b, INPUT_MOD_LSHIFT) == '~');
    assert(KeyboardCodepoint(BROOK_KEYBOARD_GB, 0x56, 0) == 0x5c);
    assert(KeyboardCodepoint(BROOK_KEYBOARD_GB, 0x56, INPUT_MOD_LSHIFT) == '|');
    assert(KeyboardCodepoint(BROOK_KEYBOARD_GB, 0x05, INPUT_MOD_ALTGR) == 0x20ac);
    char bytes[3];
    assert(KeyboardUtf8(0x20ac, bytes) == 3 && uint8_t(bytes[0]) == 0xe2 &&
           uint8_t(bytes[1]) == 0x82 && uint8_t(bytes[2]) == 0xac);
    assert(brook_keyboard_layout_parse("gb\r\n", BROOK_KEYBOARD_US) == BROOK_KEYBOARD_GB);
    assert(brook_keyboard_layout_parse("gbx", BROOK_KEYBOARD_US) == BROOK_KEYBOARD_US);
    assert(brook_cursor_size_parse("48\r", 24) == 48);
    assert(brook_cursor_size_parse("37", 32) == 32);
    assert(KeyboardCodepoint(BROOK_KEYBOARD_GB, 0x29, INPUT_MOD_ALTGR) == '|');
    assert(KeyboardCodepoint(BROOK_KEYBOARD_GB, 0x29, INPUT_MOD_ALTGR|INPUT_MOD_LSHIFT) == '|');
    assert(KeyboardCodepoint(BROOK_KEYBOARD_GB, 0x05, INPUT_MOD_ALTGR|INPUT_MOD_LSHIFT) == 0x00bc);
    bool placed=false;
    int32_t x=0, y=0;
    const OutputRect outputs[]={{0,0,3840,2160},{3840,0,3840,2160}};
    PlaceDesktopPointer(outputs,2,placed,x,y);
    assert(placed && x==1920 && y==1080);
    x=5000; y=1200;
    PlaceDesktopPointer(outputs,2,placed,x,y);
    assert(x==5000 && y==1200);
    PlaceDesktopPointer(outputs,1,placed,x,y);
    assert(x==1920 && y==1080);
    placed=false; x=0; y=0;
    const OutputRect single={0,0,800,600};
    PlaceDesktopPointer(&single,1,placed,x,y);
    assert(placed && x==400 && y==300);

    CursorLocator locator;
    assert(locator.Phase(true,0,0,10)==0);
    assert(locator.Phase(true,1,0,10009)==0);
    assert(locator.Phase(true,1,0,20008)==0);
    assert(locator.Phase(true,2,0,20009)==1);
    assert(locator.Phase(true,2,0,20019)==11);
    assert(locator.Phase(true,2,0,20359)==CursorLocator::PulseMs+1);
    assert(locator.Phase(true,2,0,20709)==0);
    assert(locator.Phase(false,2,0,40000)==0);
    assert(locator.Phase(true,3,0,40001)==0);
    static CursorImage image;
    static CursorFrame located;
    image.pixels[0]=0xffffffff;
    ComposeCursorFrame(image,1,24,located);
    assert(located.hotX==35 && located.hotY==35);
    assert(located.pixels[located.hotY*CursorFrameCapacity+located.hotX]==0xffffffff);
    assert(located.pixels[located.hotY*CursorFrameCapacity+located.hotX-31]==0xffffffff);
    assert(located.pixels[located.hotY*CursorFrameCapacity+located.hotX-35]==0xff000000);
    // Phase 0 is the plain image, at its own size and hotspot, and clears
    // what the ring frame used.
    ComposeCursorFrame(image,0,24,located);
    assert(located.width==12 && located.height==16 && located.hotX==0 && located.hotY==0);
    assert(located.pixels[0]==0xffffffff);
    for (uint32_t i=1; i<CursorFrameCapacity*CursorFrameCapacity; ++i) assert(!located.pixels[i]);
    static CursorImage hidpiImage;
    static CursorFrame hidpi;
    hidpiImage.pixels[0]=0xff123456;
    ComposeCursorFrame(hidpiImage,CursorLocator::PulseMs+1,48,hidpi);
    assert(hidpi.hotX==42 && hidpi.hotY==42);
    assert(hidpi.pixels[hidpi.hotY*CursorFrameCapacity+hidpi.hotX]==0xff123456);
    assert(hidpi.pixels[hidpi.hotY*CursorFrameCapacity+hidpi.hotX-37]==0xffffffff);
}
