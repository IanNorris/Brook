/* Exercise the real Settings writer without opening a GTK display. */
#define main brook_settings_app_main
#include "settings.c"
#undef main

#include <glib/gstdio.h>

static void check_pro_mode(gboolean expected)
{
    GKeyFile *file=g_key_file_new();
    GError *error=NULL;
    g_assert_true(g_key_file_load_from_file(file,settings_path,0,&error));
    g_assert_no_error(error);
    char *value=g_key_file_get_value(file,BROOK_EXPERIENCE_GROUP,BROOK_EXPERIENCE_DETAILS_KEY,NULL);
    int from_ini=BROOK_EXPERIENCE_PRO_MODE_DEFAULT;
    if(value){
        char *line=g_strconcat(BROOK_EXPERIENCE_DETAILS_KEY,"=",value,NULL);
        from_ini=brook_experience_pro_mode_setting(from_ini,line);
        g_free(line);g_free(value);
    }
    g_assert_cmpint(from_ini,==,expected);
    g_assert_cmpint(brook_user_technical_details(settings_path),==,expected);
    g_assert_false(g_key_file_has_key(file,"Desktop","show_advanced_details",NULL));
    g_assert_cmpint(g_key_file_get_integer(file,"Other","retained",NULL),==,27);
    g_key_file_unref(file);
}

static void check_media(int expected)
{
    GKeyFile *file=g_key_file_new();
    GError *error=NULL;
    g_assert_true(g_key_file_load_from_file(file,settings_path,0,&error));
    g_assert_no_error(error);
    if(expected<0)g_assert_false(g_key_file_has_key(file,"Desktop","taskbar_media",NULL));
    else g_assert_cmpint(g_key_file_get_integer(file,"Desktop","taskbar_media",NULL),==,expected);
    g_key_file_unref(file);
}

static void save(gboolean value)
{
    GError *error=NULL;
    g_assert_true(save_appearance(BROOK_THEME_SELECTION_DEFAULT,100,BROOK_APPEARANCE_DEFAULT,
                                  value,&error));
    g_assert_no_error(error);
}

static void check_rain(const char *directory)
{
    char path[4096];
    g_assert_true(brook_rain_preferences_path(settings_path,path,sizeof(path)));
    char *expected=g_build_filename(directory,"rain.ini",NULL);
    g_assert_cmpstr(path,==,expected);
    g_free(expected);
    g_assert_true(brook_rain_preferences_equal(load_rain(),brook_rain_defaults()));

    GError *error=NULL;
    const struct BrookRainPreferences always={BROOK_RAIN_ALWAYS,200,BROOK_RAIN_GPU};
    g_assert_true(save_rain(always,&error));
    g_assert_no_error(error);
    g_assert_true(brook_rain_preferences_equal(load_rain(),always));
    GStatBuf original,current;
    g_assert_cmpint(g_stat(path,&original),==,0);
    g_assert_cmpint(original.st_mode & 0777,==,0600);

    const struct BrookRainPreferences off={BROOK_RAIN_OFF,0,BROOK_RAIN_GPU};
    rain_saved=always;
    rain_selection=off;
    selected_theme=BROOK_THEME_SELECTION(BROOK_THEME_OPAQUE,BROOK_MODE_LIGHT,BROOK_HUE_BLUE);
    g_assert_true(apply_rain_settings(&error));
    g_assert_no_error(error);
    g_assert_true(brook_rain_preferences_equal(load_rain(),always));
    selected_theme=BROOK_THEME_SELECTION(BROOK_THEME_GLASS,BROOK_MODE_LIGHT,BROOK_HUE_BLUE);
    g_assert_true(apply_rain_settings(&error));
    g_assert_no_error(error);
    g_assert_true(brook_rain_preferences_equal(load_rain(),off));
    g_assert_cmpint(g_stat(path,&current),==,0);
    g_assert_cmpuint(original.st_ino,!=,current.st_ino);
    g_assert_cmpint(current.st_mode & 0777,==,0600);
    original=current;
    g_assert_true(apply_rain_settings(&error));
    g_assert_no_error(error);
    g_assert_cmpint(g_stat(path,&current),==,0);
    g_assert_cmpuint(original.st_ino,==,current.st_ino);
    check_pro_mode(TRUE);
    g_assert_cmpint(g_remove(path),==,0);
}

static void check_weather(const char *directory)
{
    char weather_path[4096],rain_path[4096];
    g_assert_true(brook_weather_preferences_path(settings_path,weather_path,sizeof(weather_path)));
    char *expected=g_build_filename(directory,"weather.ini",NULL);
    g_assert_cmpstr(weather_path,==,expected);
    g_free(expected);
    g_assert_true(brook_rain_preferences_path(settings_path,rain_path,sizeof(rain_path)));
    GError *error=NULL;
    const char *rain="[Rain]\nmode=always\nscale_percent=86\ndriver=gpu\n";
    g_assert_true(g_file_set_contents(rain_path,rain,-1,&error));
    g_assert_no_error(error);
    weather_saved=weather_selection=load_weather();
    g_assert_cmpint(weather_selection.kind,==,BROOK_WEATHER_RAIN);
    g_assert_cmpuint(weather_selection.amount_percent,==,100);
    g_assert_cmpint(weather_selection.fall,==,BROOK_SNOW_SHOWERS);
    g_assert_true(weather_selection.settle);
    g_assert_true(apply_weather_settings(&error));
    g_assert_no_error(error);
    g_assert_false(g_file_test(weather_path,G_FILE_TEST_EXISTS));

    weather_selection=(struct BrookWeatherPreferences){BROOK_WEATHER_SNOW,173,BROOK_SNOW_STEADY,0};
    g_assert_true(apply_weather_settings(&error));
    g_assert_no_error(error);
    struct BrookWeatherPreferences read=load_weather();
    g_assert_cmpint(read.kind,==,BROOK_WEATHER_SNOW);
    g_assert_cmpuint(read.amount_percent,==,173);
    g_assert_cmpint(read.fall,==,BROOK_SNOW_STEADY);
    g_assert_false(read.settle);
    GStatBuf initial,next;
    g_assert_cmpint(g_stat(weather_path,&initial),==,0);
    g_assert_cmpint(initial.st_mode & 0777,==,0600);
    g_assert_true(apply_weather_settings(&error));
    g_assert_no_error(error);
    g_assert_cmpint(g_stat(weather_path,&next),==,0);
    g_assert_cmpuint(initial.st_ino,==,next.st_ino);

    gchar *text=NULL;
    g_assert_true(g_file_get_contents(rain_path,&text,NULL,&error));
    g_assert_no_error(error);
    g_assert_cmpstr(text,==,rain);
    g_free(text);
    g_assert_cmpint(g_remove(weather_path),==,0);
    g_assert_cmpint(g_remove(rain_path),==,0);
}

static void check_display_idle(long seconds)
{
    GKeyFile *file=g_key_file_new();
    g_assert_true(g_key_file_load_from_file(file,settings_path,0,NULL));
    if(seconds<0)g_assert_false(g_key_file_has_key(file,"Desktop",BROOK_DISPLAY_IDLE_KEY,NULL));
    else g_assert_cmpint(g_key_file_get_integer(file,"Desktop",BROOK_DISPLAY_IDLE_KEY,NULL),==,seconds);
    g_key_file_unref(file);
}

int main(void)
{
    GError *error=NULL;
    g_assert_cmpstr(pro_mode_label,==,"Pro mode");
    g_assert_cmpstr(pro_mode_tooltip,==,"Show technical details where available, including system message diagnostics and detailed CPU and memory views.");
    char *directory=g_dir_make_tmp("brook-settings-test-XXXXXX",&error);
    g_assert_no_error(error);
    g_assert_nonnull(directory);
    settings_path=g_build_filename(directory,"settings.ini",NULL);
    g_assert_true(g_file_set_contents(settings_path,"[Desktop]\nscale=100\n[Other]\nretained=27\n",-1,&error));
    g_assert_no_error(error);
    check_pro_mode(FALSE);
    /* Existing settings already used by brook-message. */
    g_assert_true(g_file_set_contents(settings_path,
        "[Desktop]\nscale=100\n[Experience]\ntechnical_details=true\n[Other]\nretained=27\n",-1,&error));
    g_assert_no_error(error);
    check_pro_mode(TRUE);
    save(FALSE);
    check_pro_mode(FALSE);
    check_display_idle(-1);
    display_idle_seconds=BROOK_DISPLAY_IDLE_DEFAULT;
    save(FALSE);
    check_display_idle(BROOK_DISPLAY_IDLE_DEFAULT);
    display_idle_seconds=0;
    save(TRUE);
    check_pro_mode(TRUE);
    check_rain(directory);
    check_weather(directory);
    check_display_idle(0);
    display_idle_seconds=-1; /* An older or unsupported backend leaves the preference alone. */
    save(TRUE);
    check_display_idle(0);
    check_media(-1);
    media_supported=TRUE;selected_media=TRUE;
    save(TRUE);check_media(1);
    media_supported=FALSE;selected_media=FALSE;
    save(TRUE);check_media(1); /* Unsupported older kernel keeps the saved preference. */
    media_supported=TRUE;
    save(TRUE);check_media(0);
    g_assert_cmpint(g_remove(settings_path),==,0);
    g_assert_cmpint(g_rmdir(directory),==,0);
    g_free(settings_path);g_free(directory);
    return 0;
}
