#pragma once

#include <gtk/gtk.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "brook_debug_pairing_ui.h"

struct RemoteDebuggingPage {
    GtkWidget *page, *enabled, *status, *pair, *operators;
    struct BrookDebugPairingUiStatus current;
    gboolean updating;
    gint64 notice_until;
};

static long remote_pairing_kernel(unsigned operation, void *record, unsigned bytes)
{
    return syscall(BROOK_SYS_DEBUG_PAIRING_UI,(long)operation,record,(long)bytes,0L,0L,0L);
}

static gboolean remote_pairing_enabled(unsigned state)
{
    return state >= BROOK_DEBUG_PAIRING_READY && state <= BROOK_DEBUG_PAIRING_PAIRED;
}

static void remote_pairing_request(struct RemoteDebuggingPage *page, unsigned action, unsigned index)
{
    struct BrookDebugPairingUiRequest request = {
        .version = BROOK_DEBUG_PAIRING_UI_VERSION, .action = action,
        .operator_index = index, .generation = page->current.generation
    };
    if (remote_pairing_kernel(BROOK_DEBUG_PAIRING_OPEN,&request,sizeof(request)) == 0)
        gtk_label_set_text(GTK_LABEL(page->status),action==BROOK_DEBUG_PAIRING_ENABLE_OR_PAIR?
                           "Confirm on this device.":"Removing pairing…");
    else
        gtk_label_set_text(GTK_LABEL(page->status),"Remote debugging request is unavailable.");
    page->notice_until=g_get_monotonic_time()+5*G_USEC_PER_SEC;
}

static gboolean remote_pairing_toggle(GtkSwitch *widget, gboolean on, gpointer data)
{
    struct RemoteDebuggingPage *page=data;
    if (page->updating) return FALSE;
    const gboolean enabled=remote_pairing_enabled(page->current.state);
    if (enabled != on) {
        remote_pairing_request(page,on?BROOK_DEBUG_PAIRING_ENABLE_OR_PAIR:BROOK_DEBUG_PAIRING_DISABLE,0);
        page->updating=TRUE;
        gtk_switch_set_active(widget,enabled);
        gtk_switch_set_state(widget,enabled);
        page->updating=FALSE;
    }
    return TRUE;
}

static void remote_pairing_new(GtkButton *button, gpointer data)
{
    (void)button;
    struct RemoteDebuggingPage *page=data;
    remote_pairing_request(page,(page->current.flags&BROOK_DEBUG_PAIRING_DISABLE_FAILED)?
                           BROOK_DEBUG_PAIRING_DISABLE:BROOK_DEBUG_PAIRING_ENABLE_OR_PAIR,0);
}

static void remote_pairing_remove(GtkButton *button, gpointer data)
{
    unsigned index=GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(button),"operator-index"));
    remote_pairing_request(data,BROOK_DEBUG_PAIRING_REMOVE,index);
}

static gboolean remote_pairing_fingerprint(const char fingerprint[65])
{
    if (fingerprint[64]) return FALSE;
    for (unsigned i=0;i<64;++i)
        if (!((fingerprint[i]>='0' && fingerprint[i]<='9') ||
              (fingerprint[i]>='a' && fingerprint[i]<='f'))) return FALSE;
    return TRUE;
}

static void remote_pairing_update(struct RemoteDebuggingPage *page,
                                  const struct BrookDebugPairingUiStatus *status)
{
    const gboolean changed=memcmp(&page->current,status,sizeof(*status))!=0;
    if (!changed && (!page->notice_until || g_get_monotonic_time()<page->notice_until)) return;
    page->notice_until=0;
    page->current=*status;
    const gboolean supported=status->state>=BROOK_DEBUG_PAIRING_OFF &&
        status->state<=BROOK_DEBUG_PAIRING_PAIRED;
    page->updating=TRUE;
    gtk_switch_set_active(GTK_SWITCH(page->enabled),remote_pairing_enabled(status->state));
    gtk_widget_set_sensitive(page->enabled,supported);
    gtk_widget_set_sensitive(page->pair,supported && !(status->flags&BROOK_DEBUG_PAIRING_DISABLE_PENDING));
    gtk_button_set_label(GTK_BUTTON(page->pair),(status->flags&BROOK_DEBUG_PAIRING_DISABLE_FAILED)?
                         "Retry removal":"Pair…");
    page->updating=FALSE;
    const char *detail=(status->flags&BROOK_DEBUG_PAIRING_DISABLE_FAILED)?
        "Access stopped for this boot. Could not save removal.":
        (status->flags&BROOK_DEBUG_PAIRING_DISABLE_PENDING)?"Removing pairing…":
        status->state==BROOK_DEBUG_PAIRING_CODE?"Pairing code is showing.":
        status->operator_count?(status->flags&BROOK_DEBUG_PAIRING_PERSISTENT)?
            "Paired with Mission Control across reboots.":"Paired with Mission Control for this boot.":
        remote_pairing_enabled(status->state)?"No paired operators.":
        supported?"Remote debugging is off.":"Remote debugging is unavailable on this build.";
    gtk_label_set_text(GTK_LABEL(page->status),detail);
    GList *children=gtk_container_get_children(GTK_CONTAINER(page->operators));
    for (GList *child=children;child;child=child->next) gtk_widget_destroy(child->data);
    g_list_free(children);
    for (unsigned i=0;supported && i<status->operator_count;++i) {
        if (!remote_pairing_fingerprint(status->fingerprint[i])) continue;
        GtkWidget *row=gtk_box_new(GTK_ORIENTATION_HORIZONTAL,8);
        char title[45];
        g_snprintf(title,sizeof(title),"Operator %.4s-%.4s",status->fingerprint[i],status->fingerprint[i]+4);
        GtkWidget *operator_label=gtk_label_new(title);
        gtk_label_set_xalign(GTK_LABEL(operator_label),0);
        gtk_widget_set_tooltip_text(operator_label,status->fingerprint[i]);
        GtkWidget *remove=gtk_button_new_with_label("Remove");
        g_object_set_data(G_OBJECT(remove),"operator-index",GUINT_TO_POINTER(i));
        g_signal_connect(remove,"clicked",G_CALLBACK(remote_pairing_remove),page);
        gtk_box_pack_start(GTK_BOX(row),operator_label,TRUE,TRUE,0);
        gtk_box_pack_end(GTK_BOX(row),remove,FALSE,FALSE,0);
        gtk_box_pack_start(GTK_BOX(page->operators),row,FALSE,FALSE,0);
        gtk_widget_show_all(row);
    }
}

static gboolean remote_pairing_refresh(gpointer data)
{
    struct RemoteDebuggingPage *page=data;
    struct BrookDebugPairingUiStatus next={0};
    if (remote_pairing_kernel(BROOK_DEBUG_PAIRING_QUERY,&next,sizeof(next)) < 0 ||
        next.version!=BROOK_DEBUG_PAIRING_UI_VERSION || next.state>BROOK_DEBUG_PAIRING_PAIRED ||
        next.operator_count>BROOK_DEBUG_PAIRING_OPERATORS)
        next=(struct BrookDebugPairingUiStatus){.version=BROOK_DEBUG_PAIRING_UI_VERSION};
    remote_pairing_update(page,&next);
    return G_SOURCE_CONTINUE;
}

static GtkWidget *remote_debugging_page(struct RemoteDebuggingPage *page)
{
    GtkWidget *box=page->page=gtk_box_new(GTK_ORIENTATION_VERTICAL,12);
    gtk_container_set_border_width(GTK_CONTAINER(box),26);
    GtkWidget *row=gtk_box_new(GTK_ORIENTATION_HORIZONTAL,12);
    GtkWidget *label=gtk_label_new("Remote debugging");
    gtk_label_set_xalign(GTK_LABEL(label),0);
    page->enabled=gtk_switch_new();
    atk_object_set_name(gtk_widget_get_accessible(page->enabled),"Remote debugging");
    gtk_box_pack_start(GTK_BOX(row),label,TRUE,TRUE,0);
    gtk_box_pack_end(GTK_BOX(row),page->enabled,FALSE,FALSE,0);
    gtk_box_pack_start(GTK_BOX(box),row,FALSE,FALSE,0);
    GtkWidget *explanation=gtk_label_new("Lets Mission Control inspect and update this device. Turn off to remove all pairings.");
    gtk_label_set_line_wrap(GTK_LABEL(explanation),TRUE);
    gtk_label_set_xalign(GTK_LABEL(explanation),0);
    gtk_box_pack_start(GTK_BOX(box),explanation,FALSE,FALSE,0);
    page->status=gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(page->status),0);
    gtk_style_context_add_class(gtk_widget_get_style_context(page->status),"muted");
    gtk_box_pack_start(GTK_BOX(box),page->status,FALSE,FALSE,0);
    page->operators=gtk_box_new(GTK_ORIENTATION_VERTICAL,6);
    gtk_box_pack_start(GTK_BOX(box),page->operators,FALSE,FALSE,0);
    page->pair=gtk_button_new_with_label("Pair…");
    gtk_widget_set_halign(page->pair,GTK_ALIGN_START);
    gtk_box_pack_start(GTK_BOX(box),page->pair,FALSE,FALSE,0);
    g_signal_connect(page->pair,"clicked",G_CALLBACK(remote_pairing_new),page);
    g_signal_connect(page->enabled,"state-set",G_CALLBACK(remote_pairing_toggle),page);
    remote_pairing_refresh(page);
    return box;
}

static void remote_pairing_link(GtkButton *button, gpointer stack)
{
    (void)button;
    gtk_stack_set_visible_child_name(GTK_STACK(stack),"system");
}
