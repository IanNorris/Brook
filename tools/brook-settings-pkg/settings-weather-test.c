/* Exercise the existing Settings form and its renderer-status reactions. */
#define main brook_settings_app_main
#include "settings.c"
#undef main

int main(int argc,char **argv)
{
    gtk_init(&argc,&argv);
    settings_path=g_strdup("/nonexistent/brook-test-settings.ini");
    selected_theme=BROOK_THEME_SELECTION(BROOK_THEME_OPAQUE,BROOK_MODE_LIGHT,BROOK_HUE_BLUE);
    GtkWidget *box=gtk_box_new(GTK_ORIENTATION_VERTICAL,8);
    add_weather_controls(box);
    gtk_widget_show_all(box);
    g_assert_cmpint(gtk_combo_box_get_active(GTK_COMBO_BOX(weather_kind)),==,BROOK_WEATHER_RAIN);
    g_assert_true(gtk_widget_get_visible(rain_section));
    g_assert_false(gtk_widget_get_visible(snow_controls));
    g_assert_false(gtk_widget_is_sensitive(rain_controls));

    gtk_combo_box_set_active(GTK_COMBO_BOX(weather_kind),BROOK_WEATHER_SNOW);
    g_assert_cmpint(gtk_combo_box_get_active(GTK_COMBO_BOX(weather_kind)),==,BROOK_WEATHER_RAIN);
    g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(weather_hint)),==,"Snow needs the GPU compositor.");

    snow_available=1;
    weather_refresh();
    gtk_combo_box_set_active(GTK_COMBO_BOX(weather_kind),BROOK_WEATHER_SNOW);
    g_assert_cmpint(weather_selection.kind,==,BROOK_WEATHER_SNOW);
    g_assert_true(gtk_widget_get_visible(snow_controls));
    g_assert_true(gtk_widget_is_sensitive(snow_amount));
    g_assert_false(gtk_widget_get_visible(rain_section));
    g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(weather_hint)),==,"Enable Snow on windows in Features and restart.");
    gtk_range_set_value(GTK_RANGE(snow_amount),200);
    gtk_combo_box_set_active(GTK_COMBO_BOX(snow_fall),BROOK_SNOW_STEADY);
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(snow_settle),FALSE);
    g_assert_cmpuint(weather_selection.amount_percent,==,200);
    g_assert_cmpint(weather_selection.fall,==,BROOK_SNOW_STEADY);
    g_assert_false(weather_selection.settle);

    snow_enabled=1;
    weather_refresh();
    g_assert_false(gtk_widget_get_visible(weather_hint));
    snow_available=0;
    weather_refresh();
    g_assert_false(gtk_widget_is_sensitive(snow_controls));
    g_assert_cmpint(weather_selection.kind,==,BROOK_WEATHER_SNOW);
    gtk_combo_box_set_active(GTK_COMBO_BOX(weather_kind),BROOK_WEATHER_OFF);
    g_assert_false(gtk_widget_get_visible(snow_controls));
    g_assert_false(gtk_widget_get_visible(rain_section));
    gtk_combo_box_set_active(GTK_COMBO_BOX(weather_kind),BROOK_WEATHER_RAIN);
    selected_theme=BROOK_THEME_SELECTION(BROOK_THEME_GLASS,BROOK_MODE_LIGHT,BROOK_HUE_BLUE);
    weather_refresh();
    g_assert_true(gtk_widget_is_sensitive(rain_controls));
    g_assert_true(gtk_widget_get_visible(rain_section));
    gtk_widget_destroy(box);
    g_free(settings_path);
    g_print("SETTINGS_WEATHER_PASS renderer capability, Opaque snow, fallback and intact rain controls\n");
    return 0;
}
