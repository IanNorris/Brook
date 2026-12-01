#pragma once

#include <gtk/gtk.h>
#include <json-glib/json-glib.h>

typedef struct FlathubActions FlathubActions;
typedef void (*FlathubListCallback)(JsonArray *rows, const char *error, guint64 selection, gpointer data);
typedef void (*FlathubChangedCallback)(gpointer data);

FlathubActions *flathub_actions_new(GtkWidget *owner, FlathubListCallback list,
                                    FlathubChangedCallback changed, gpointer data);
GtkWidget *flathub_actions_widget(FlathubActions *actions);
GtkWidget *flathub_actions_queue_widget(FlathubActions *actions);
void flathub_actions_refresh(FlathubActions *actions);
void flathub_actions_list(FlathubActions *actions, const char *view, guint64 selection);
void flathub_actions_select(FlathubActions *actions, const char *id, const char *name, gboolean updates);
