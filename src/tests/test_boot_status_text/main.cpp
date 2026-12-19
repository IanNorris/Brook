#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>
#include <tuple>
#include "boot_status_text.h"
#include "boot_splash.h"
#include "boot_activity.h"
using namespace brook;
int main()
{
    assert(!strcmp(BootStatusText("Network"), "Starting network"));
    assert(!strcmp(BootStatusText("Desktop services"), "Starting desktop"));
    assert(!strcmp(BootStatusText("Storage"), "Finding storage"));
    assert(!BootStatusText("Networks") && !BootStatusText("") && !BootStatusText(nullptr));
    for (const char* s : {"Kernel","Memory","ACPI","SMP","Filesystem","Storage","Modules","Display","Network",
                          "Syscalls","Scheduler","Desktop services","Desktop assets","Ready"}) {
        const char* t = BootStatusText(s);
        assert(t && *t && !strchr(t, '%'));
    }
    // The overlay rectangle is exactly the bar DrawBootSplash paints, at the
    // real 4K mode and a small one where the logo is halved.
    const uint32_t logo[4 * 4] = {};
    for (auto [w, h, lw, lh] : {std::tuple<uint32_t,uint32_t,uint32_t,uint32_t>{3840, 2160, 256, 256},
                                {200, 150, 256, 64}}) {
        std::vector<uint32_t> fb(size_t(w) * h, 0x123456);
        std::vector<uint32_t> big(size_t(lw) * lh, 0);
        DrawBootSplash(fb.data(), w, h, w, big.data(), lw, lh, 50);
        const auto bar = BootSplashBarRect(w, h, lw, lh);
        assert(bar.width && bar.x + bar.width <= w && bar.y + 8 <= h);
        assert(fb[size_t(bar.y) * w + bar.x] == 0x4c80c0);                       // filled part
        assert(fb[size_t(bar.y + 7) * w + bar.x + bar.width - 1] == 0x293342);   // empty part
        assert(bar.y == 0 || fb[size_t(bar.y - 1) * w + bar.x] != 0x4c80c0);     // starts here
    }
    (void)logo;

    // Elapsed time: m:ss under an hour, h:mm:ss above; truncation is safe.
    char t[16];
    BootFormatElapsed(0, t, sizeof(t)); assert(!strcmp(t, "0:00"));
    BootFormatElapsed(9999, t, sizeof(t)); assert(!strcmp(t, "0:09"));
    BootFormatElapsed(301000, t, sizeof(t)); assert(!strcmp(t, "5:01"));
    BootFormatElapsed(3599000, t, sizeof(t)); assert(!strcmp(t, "59:59"));
    BootFormatElapsed(3600000 + 62000, t, sizeof(t)); assert(!strcmp(t, "1:01:02"));
    assert(BootFormatElapsed(301000, t, 3) == 2 && !strcmp(t, "5:"));
    assert(BootFormatElapsed(1, nullptr, 8) == 0);

    // A plain stage: no detail until it has run BootStageElapsedAfterMs.
    BootActivityBoard board;
    BootSplashLines lines;
    BootComposeSplashLines(board, "Starting desktop", 1000, 1000 + BootStageElapsedAfterMs - 1, lines);
    assert(!strcmp(lines.headline, "Starting desktop") && !lines.detail[0] && !lines.ticking);
    BootComposeSplashLines(board, "Starting desktop", 1000, 1000 + 42000, lines);
    assert(!strcmp(lines.detail, "Elapsed 0:42") && lines.ticking);

    // The 19 Dec RTX recovery: the encrypted volume (~10 s) and BROOK_SYSTEM
    // (~300 s) checks run together after an unclean reset.
    const int system = board.Begin("Checking system disk", true, 13300);
    const int crypt = board.Begin("Checking encrypted volume", true, 13400);
    assert(system >= 0 && crypt >= 0 && system != crypt && board.Active() == 2 && board.Recovering());
    BootComposeSplashLines(board, "Starting desktop", 13255, 20300, lines);
    assert(!strcmp(lines.headline, BootRecoveryHeadline));
    assert(!strcmp(lines.detail, "Checking system disk 0:07  |  Checking encrypted volume 0:06"));
    board.End(crypt);
    board.End(crypt);                       // a second End is harmless
    BootComposeSplashLines(board, "Starting desktop", 13255, 13300 + 151000, lines);
    assert(!strcmp(lines.headline, BootRecoveryHeadline) && !strcmp(lines.detail, "Checking system disk 2:31"));
    board.Update(system, "Checking system disk (pass 2)");
    BootComposeSplashLines(board, "Starting desktop", 13255, 13300 + 151000, lines);
    assert(!strcmp(lines.detail, "Checking system disk (pass 2) 2:31"));
    board.End(system);
    assert(!board.Active() && !board.Recovering());
    BootComposeSplashLines(board, "Starting desktop", 313000, 313500, lines);
    assert(!strcmp(lines.headline, "Starting desktop") && !lines.detail[0]);

    // A forced (clean) check is not a recovery: the stage headline stays.
    const int forced = board.Begin("Checking system disk", false, 0);
    BootComposeSplashLines(board, "Starting desktop", 0, 5000, lines);
    assert(!strcmp(lines.headline, "Starting desktop") && !strcmp(lines.detail, "Checking system disk 0:05"));
    board.End(forced);

    // Full board: Begin refuses, invalid ids are ignored, long text is cut.
    for (unsigned i = 0; i < BootActivitySlots; ++i)
        assert(board.Begin("Checking a volume with a very long name that will not fit in the slot", false, i) == int(i));
    assert(board.Begin("one more", false, 0) == -1);
    board.Update(-1, "x"); board.End(99); board.End(-1);
    assert(board.Active() == BootActivitySlots);
    assert(strlen(board.slots[0].text) == BootActivityTextBytes - 1);
    BootComposeSplashLines(board, "Starting desktop", 0, 100000, lines);
    assert(strlen(lines.detail) == BootSplashLineBytes - 1);

    // Text rows: under the bar, both lines inside the screen, including tiny
    // screens where the bar sits near the bottom.
    for (auto [w, h] : {std::tuple<uint32_t,uint32_t>{3840, 2160}, {1920, 1080}, {640, 480}, {200, 150}}) {
        const auto bar = BootSplashBarRect(w, h, 256, 256);
        const auto rows = BootStatusLayout(w, h, bar.y, 16);
        assert(rows.top + rows.rows <= h && (bar.y + 12 >= h || rows.top >= bar.y + 8));
        assert(rows.detailTop > rows.headlineTop && rows.scale == (w >= 2560 ? 2u : 1u));
        if (w >= 640) assert(rows.detailTop + 16 * rows.scale <= rows.top + rows.rows);
    }
    std::puts("boot status text: PASS");
}
