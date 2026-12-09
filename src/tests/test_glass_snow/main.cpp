#include <cassert>
#include <cmath>
#include <cstring>

#include "brook_motion_gesture.h"
#include "glass_snow.h"

static void TestPreferences()
{
    auto p = brook_weather_defaults();
    assert(p.kind == BROOK_WEATHER_RAIN && p.amount_percent == 100);
    assert(p.fall == BROOK_SNOW_SHOWERS && p.settle);
    char path[64];
    assert(brook_weather_preferences_path("/data/home/settings.ini", path, sizeof(path)));
    assert(!strcmp(path, "/data/home/weather.ini"));
    assert(!brook_weather_preferences_path("settings.ini", path, 10));
    char basic[] = "[Weather]\nkind=rain\n";
    assert(brook_weather_parse_preferences(basic, &p) && p.kind == BROOK_WEATHER_RAIN && p.settle);
    char seasonal[] = "# prefs\r\n[Weather]\r\n kind = seasonal \r\n[Snow]\namount_percent=200\nfall=steady\nsettle=off\n";
    assert(brook_weather_parse_preferences(seasonal, &p));
    assert(p.kind == BROOK_WEATHER_SEASONAL && p.amount_percent == 200 && !p.settle && p.fall == BROOK_SNOW_STEADY);
    for (unsigned month = 1; month <= 12; ++month)
        assert((brook_weather_resolve(p.kind, month) == BROOK_WEATHER_SNOW) == (month <= 2 || month == 12));
    char bad[] = "[Weather]\nkind=snow\n[Snow]\namount_percent=201\n";
    assert(!brook_weather_parse_preferences(bad, &p) && p.kind == BROOK_WEATHER_RAIN);
    char duplicate[] = "[Weather]\nkind=snow\nkind=off\n";
    assert(!brook_weather_parse_preferences(duplicate, &p));
    char numeric[] = "[Weather]\nkind=snow\n[Snow]\nsettle=0\n";
    assert(!brook_weather_parse_preferences(numeric, &p)); // prefill is a separate runtime setting
}

static void TestMotion()
{
    BrookMotionGesture motion{};
    uint64_t now = 0;
    double x = 0;
    brook_motion_sample(&motion, 0, 0, now, 1, 1);
    for (int i = 1; i < 40; ++i) {
        x += (i < 20 ? i * 20 : 400) * 0.01;
        const auto change = brook_motion_sample(&motion, x, 0, now += 10000000, 1, 1);
        assert(!change.shed && !change.shake);
    }
    motion = {};
    brook_motion_sample(&motion, 0, 0, 0, 1, 1);
    assert(brook_motion_sample(&motion, 0, 18, 10000000, 1, 1).shed == 0.5);
    assert(!brook_motion_sample(&motion, 0, 36, 20000000, 1, 1).shed);
    motion = {};
    now=0;
    x=0;
    brook_motion_sample(&motion, x, 0, now, 1, 1);
    unsigned shakes = 0;
    for (int trip = 0; trip < 4; ++trip) {
        for (int i = 0; i < 16; ++i) {
            x += trip % 2 ? -24 : 24;
            const auto change = brook_motion_sample(&motion, x, 0, now += 10000000, 1, 1);
            if (change.shake) {
                assert(trip == 3 && change.vx < -1400);
                ++shakes;
            }
        }
    }
    assert(shakes == 1);
    motion = {};
    brook_motion_sample(&motion, 0, 0, 0, 1, 1);
    for (int i = 1; i < 30; ++i)
        assert(!brook_motion_sample(&motion, i % 2 ? 40 : 0, 0, i*10000000ull, 1, 1).shake);
}

static void TestShowers()
{
    GlassSnowShower shower{};
    glass_snow_shower_step(&shower, 0, BROOK_SNOW_SHOWERS, 100, 1);
    const auto first = shower.remaining;
    assert(shower.falling && first >= 240 && first < 480 && shower.density == 0);
    glass_snow_shower_step(&shower, 6, BROOK_SNOW_SHOWERS, 100, 1);
    assert(fabs(shower.density - (1-exp(-1.0))) < 1e-10);
    const auto beforePause = shower;
    glass_snow_shower_step(&shower, 400, BROOK_SNOW_SHOWERS, 100, 0);
    assert(shower.remaining == beforePause.remaining && shower.density == beforePause.density);
    glass_snow_shower_step(&shower, shower.remaining, BROOK_SNOW_SHOWERS, 100, 1);
    assert(!shower.falling && shower.remaining >= 360 && shower.remaining < 720);
    glass_snow_shower_step(&shower, 32, BROOK_SNOW_SHOWERS, 100, 1);
    assert(shower.density == 0);
    assert(!glass_snow_air_damage(&shower, 0, 3, GLASS_SNOW_FRAME_NS, 0, 0));
    glass_snow_shower_step(&shower, 10, BROOK_SNOW_STEADY, 100, 1);
    assert(shower.falling && shower.density > 0);
    assert(glass_snow_air_damage(&shower, 0, 3, GLASS_SNOW_FRAME_NS, 0, 0));
    assert(!glass_snow_air_damage(&shower, 0, 0, GLASS_SNOW_FRAME_NS, 0, 0));
    assert(!glass_snow_air_damage(&shower, 1, 3, GLASS_SNOW_FRAME_NS, 0, 0));
    assert(!glass_snow_air_damage(&shower, 0, 3, GLASS_SNOW_FRAME_NS, 0, 1));
    unsigned counts[3];
    assert(glass_snow_counts(3840, 2160, 100, 0, counts) == 259);
    assert(counts[0] == 150 && counts[1] == 85 && counts[2] == 24);
    assert(glass_snow_counts(3840, 2160, 100, 1, counts) == 118 && counts[2] == 0);
    assert(glass_snow_counts(16384, 16384, 200, 0, counts) == 512);
    GlassSnowHead head{};
    const auto wind = glass_snow_wind(0.5, 42);
    glass_snow_head_step(&head, 1, 1, wind, 3840, 2160, 1);
    assert(head.fall[0] == 50 && head.fall[1] == 90 && head.fall[2] == 150);
    glass_snow_head_step(&head, 1, 4, wind, 3840, 2160, 0);
    assert(head.fall[2] == 150);
    glass_snow_head_step(&head, 1, 0.5, wind, 3840, 2160, 1);
    assert(head.fall[2] == 225);
    const auto halfway = glass_snow_switch_away(BROOK_WEATHER_RAIN, 2000000000ull);
    assert(halfway.air_alpha == 0 && halfway.cap_alpha == 0.5 && !halfway.allow_rain && halfway.changing);
    const auto finished = glass_snow_switch_away(BROOK_WEATHER_RAIN, 4000000000ull);
    assert(finished.air_alpha == 0 && finished.cap_alpha == 0 && finished.allow_rain && !finished.changing);
}

static void TestLedges()
{
    GlassSnowLedge ledge{};
    assert(!glass_snow_ledge_geometry(&ledge, BROOK_DESKTOP_SURFACE_VOLUME_POPUP, 0, 0, 1600, 100, 0, 1));
    assert(!glass_snow_ledge_geometry(&ledge, BROOK_DESKTOP_SURFACE_TASKBAR, 0, 0, 119, 100, 0, 1));
    assert(!glass_snow_ledge_geometry(&ledge, BROOK_DESKTOP_SURFACE_FRAME, 0, 0, 1600, 7, 0, 1));
    assert(glass_snow_ledge_geometry(&ledge, BROOK_DESKTOP_SURFACE_FRAME, 10, 200, 1600, 200, 24, 1));
    assert(ledge.samples == 201);
    auto strip = glass_snow_strip(&ledge);
    assert(strip.x0 == 10 && strip.x1 == 1610 && strip.y0 == 170 && strip.y1 == 205);
    GlassSnowRect monitor = {800, 0, 1800, 1000};
    GlassSnowRect damage[2];
    assert(!glass_snow_cap_damage(&ledge, &ledge, &monitor, 0, 0, damage));
    assert(glass_snow_cap_damage(&ledge, &ledge, &monitor, 0, 1, damage) == 1);
    assert(damage[0].x0 == 800 && damage[0].x1 == 1610);
    auto moved = ledge;
    moved.x += 140;
    moved.top += 100;
    assert(glass_snow_cap_damage(&ledge, &moved, &monitor, 0, 0, damage) == 2);
    assert(damage[0].y0 == 170 && damage[1].y0 == 270);
    assert(!glass_snow_cap_damage(&ledge, &moved, &monitor, 1, 1, damage));
    GlassSnowRow snow{};
    assert(!glass_snow_row_prefill(&snow, &ledge, 72, 0));
    const GlassSnowRect cover = {410, 120, 810, 201};
    uint8_t sheltered[GLASS_SNOW_MAX_SAMPLES]{};
    for (unsigned i = 0; i < ledge.samples; ++i) sheltered[i] = glass_snow_sheltered(&ledge, i, &cover, 1);
    for (unsigned step = 0; step < 600; ++step) {
        glass_snow_row_step(&snow, &ledge, sheltered, 72, step, 0.5, 100, 1);
        if (step == 59) {
            unsigned maxHeight = 0;
            for (unsigned i = 0; i < ledge.samples; ++i)
                if (snow.texels[i] > maxHeight) maxHeight = snow.texels[i];
            assert(maxHeight >= 12 && maxHeight <= 15);
        }
    }
    unsigned high = 0;
    for (unsigned i = 1; i < ledge.samples; ++i) {
        if (snow.texels[i] > high) high = snow.texels[i];
        assert(snow.height[i] <= 28*256);
        assert(abs(int(snow.height[i]) - int(snow.height[i-1])) <= 3*256);
    }
    assert(high >= 72 && high <= 88 && snow.texels[75] == 0);
    assert(snow.texels[0] == 0 && snow.texels[200] == 0 && snow.texels[2] < snow.texels[20]);
    assert(!glass_snow_row_step(&snow, &ledge, nullptr, 72, 601, 2, 100, 0));
    assert(glass_snow_row_step(&snow, &ledge, nullptr, 72, 602, 180, 100, 0));
    GlassSnowLedge narrower{};
    assert(glass_snow_ledge_geometry(&narrower, BROOK_DESKTOP_SURFACE_FRAME, 110, 200, 1200, 200, 24, 1));
    GlassSnowRow retained{};
    assert(glass_snow_row_resize(&retained, &snow, &ledge, &narrower) > 0);
    assert(retained.height[0] == 0 && retained.height[50] == 0); // same originally sheltered x
    double removed = 0;
    const auto beforeShake = retained.height[100];
    assert(glass_snow_row_shed(&retained, &narrower, glass_snow_shake_fraction(0, 150000000), &removed));
    assert(abs(int(retained.height[100]) - int(beforeShake/2)) <= 1 && removed > 0);
    assert(glass_snow_row_shed(&retained, &narrower, glass_snow_shake_fraction(150000000, 300000000), &removed));
    for (unsigned i = 0; i < narrower.samples; ++i) assert(retained.height[i] == 0 && retained.texels[i] == 0);
    assert(glass_snow_ledge_geometry(&narrower, BROOK_DESKTOP_SURFACE_DOCK, 0, 20, 10000, 20, 12, 0.5));
    assert(narrower.samples == GLASS_SNOW_MAX_SAMPLES);
}

int main()
{
    TestPreferences();
    TestMotion();
    TestShowers();
    TestLedges();
}
