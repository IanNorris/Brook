#define _GNU_SOURCE
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "brook_debug_pairing_ui.h"

static struct BrookDebugPairingUiStatus status={
    .version=BROOK_DEBUG_PAIRING_UI_VERSION,.state=BROOK_DEBUG_PAIRING_OFF,.generation=9
};
static struct BrookDebugPairingUiRequest last;
static unsigned requests;

static long local_syscall(long sys, ...)
{
    assert(sys==BROOK_SYS_DEBUG_PAIRING_UI);
    va_list args;
    va_start(args,sys);
    const long operation=va_arg(args,long);
    void *out=va_arg(args,void*);
    const long bytes=va_arg(args,long);
    va_end(args);
    if (operation==BROOK_DEBUG_PAIRING_QUERY) {
        assert(bytes==(long)sizeof(status));
        memcpy(out,&status,sizeof(status));
    } else {
        assert(operation==BROOK_DEBUG_PAIRING_OPEN && bytes==(long)sizeof(last));
        memcpy(&last,out,sizeof(last));
        ++requests;
    }
    return 0;
}

#include <unistd.h>
#define syscall local_syscall
#include "remote-debugging.h"
#undef syscall

int main(int argc,char **argv)
{
    gtk_init(&argc,&argv);
    GtkWidget *pages=gtk_stack_new();
    struct RemoteDebuggingPage model={0};
    gtk_stack_add_titled(GTK_STACK(pages),gtk_label_new("About"),"about","About");
    gtk_stack_add_titled(GTK_STACK(pages),remote_debugging_page(&model),"system","System");
    gtk_widget_show_all(pages);
    gtk_stack_set_visible_child_name(GTK_STACK(pages),"about");
    remote_pairing_link(NULL,pages);
    assert(!strcmp(gtk_stack_get_visible_child_name(GTK_STACK(pages)),"system"));
    assert(!gtk_switch_get_active(GTK_SWITCH(model.enabled)));
    assert(gtk_widget_get_sensitive(model.enabled));
    gtk_switch_set_active(GTK_SWITCH(model.enabled),TRUE);
    assert(requests==1 && last.action==BROOK_DEBUG_PAIRING_ENABLE_OR_PAIR && last.generation==9);
    assert(!gtk_switch_get_active(GTK_SWITCH(model.enabled)));

    status.state=BROOK_DEBUG_PAIRING_PAIRED;
    status.generation=10;
    status.operator_count=1;
    memset(status.fingerprint[0],'a',64);
    remote_pairing_refresh(&model);
    assert(gtk_switch_get_active(GTK_SWITCH(model.enabled)));
    GList *list=gtk_container_get_children(GTK_CONTAINER(model.operators));
    assert(g_list_length(list)==1);
    GList *row=gtk_container_get_children(GTK_CONTAINER(list->data));
    assert(g_list_length(row)==2);
    assert(!strcmp(gtk_label_get_text(GTK_LABEL(row->data)),"Operator aaaa-aaaa"));
    gtk_button_clicked(GTK_BUTTON(g_list_last(row)->data));
    assert(requests==2 && last.action==BROOK_DEBUG_PAIRING_REMOVE && last.generation==10);
    g_list_free(row);g_list_free(list);
    gtk_switch_set_active(GTK_SWITCH(model.enabled),FALSE);
    assert(requests==3 && last.action==BROOK_DEBUG_PAIRING_DISABLE);
    assert(gtk_switch_get_active(GTK_SWITCH(model.enabled)));

    status.state=BROOK_DEBUG_PAIRING_UNAVAILABLE;
    status.operator_count=0;
    remote_pairing_refresh(&model);
    assert(!gtk_widget_get_sensitive(model.enabled));
    assert(!gtk_widget_get_sensitive(model.pair));
    gtk_widget_destroy(pages);
    puts("SETTINGS_PAIRING_PASS");
}
