#define _GNU_SOURCE
#include "flathub_page.h"
#include <gtk/gtk.h>
#include <gdk/gdkwayland.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include "brook_gtk_appearance.h"

#define INDEX_PATH "/nix/index/packages.idx"
#define MANIFEST_PATH "/nix/profile/manifest.tsv"
#define RESULT_LIMIT 200
static const char *index_path=INDEX_PATH,*manifest_path=MANIFEST_PATH;

typedef struct { char *name,*version,*description,*search; gboolean available; } Package;
static GPtrArray *catalog;
static GHashTable *installed;
static GtkWidget *window,*search,*only_installed,*list,*status,*install_button,*remove_button,*cancel_button,*spinner,*log_view;
static GtkWidget *hint_row,*hint_label,*open_button,*pin_button;
static GtkListStore *model;
static GSubprocess *child;
static gboolean busy,waited,drained,operation_finished,cancel_sent,close_after_operation;
static int child_status;
static char *output_error;
static guint filter_idle;
static guint scan_at,matches;
static char *query;
static Package *chosen;
static char *operated_name;  /* package of the last install/remove */

/* How to start an installed package, from `nix classify` key=value lines:
 * a launcher entry (Terminal=false) → the launcher; a GUI program without
 * one → Open plus an optional, user-chosen Add to launcher; otherwise the
 * Terminal command. Launcher icons are never created automatically. */
typedef struct { char *package,*kind,*launcher,*launcher_name,*program,*command,*reason; } Hint;
static Hint *hint;
static gboolean pinning;
static void hint_free(Hint *h) {
    if(!h)return;
    g_free(h->package);g_free(h->kind);g_free(h->launcher);g_free(h->launcher_name);
    g_free(h->program);g_free(h->command);g_free(h->reason);g_free(h);
}
static Hint *hint_parse(const char *text) {
    Hint *h=g_new0(Hint,1);
    char **lines=g_strsplit(text?text:"","\n",64);
    for(char **l=lines;*l;++l) {
        char *eq=strchr(*l,'=');if(!eq)continue;*eq=0;const char *v=eq+1;
        char **slot=!strcmp(*l,"package")?&h->package:!strcmp(*l,"kind")?&h->kind:!strcmp(*l,"launcher")?&h->launcher:
            !strcmp(*l,"launcher_name")?&h->launcher_name:!strcmp(*l,"program")?&h->program:
            !strcmp(*l,"command")?&h->command:!strcmp(*l,"reason")?&h->reason:NULL;
        if(slot){g_free(*slot);*slot=g_utf8_make_valid(v,-1);}
    }
    g_strfreev(lines);
    if(!h->package||!h->kind){hint_free(h);return NULL;}
    return h;
}
static gboolean hint_is_gui(const Hint *h) { return h&&(!strcmp(h->kind,"gui")||!strcmp(h->kind,"probably-gui")); }
static gboolean hint_can_open(const Hint *h) {
    /* A package with its own launcher entry is opened from the launcher. */
    return hint_is_gui(h)&&!(h->launcher&&!strcmp(h->launcher,"package"))&&h->command&&g_str_has_prefix(h->command,"/nix/profile/bin/")&&!strchr(h->command+17,'/');
}
static gboolean hint_can_pin(const Hint *h) { return hint_can_open(h)&&h->launcher&&!strcmp(h->launcher,"none"); }
static char *hint_text(const Hint *h) {
    const char *program=h->program?h->program:h->package;
    if(!strcmp(h->kind,"unsupported"))
        return g_strdup_printf("Installed, but %s is not a 64-bit x86 program, so Brook cannot run it. You can remove it.",program);
    if(h->launcher&&!strcmp(h->launcher,"package"))
        return g_strdup_printf("%s is installed. Open “%s” from the launcher.",h->package,h->launcher_name?h->launcher_name:program);
    if(hint_is_gui(h)) {
        const char *how=!strcmp(h->kind,"probably-gui")?"looks like a desktop program":"is a desktop program";
        if(h->launcher&&!strcmp(h->launcher,"added"))
            return g_strdup_printf("%s is installed and in the launcher. You can also open it here.",program);
        return g_strdup_printf("%s %s without a launcher entry. Open it here, or add it to the launcher.",program,how);
    }
    if(!strcmp(h->kind,"cli"))return g_strdup_printf("Installed: run `%s` from Terminal.",program);
    return g_strdup_printf("Installed. %s has no programs to run (library or data package).",h->package);
}
static void hint_show(void) {
    if(!hint_row)return;
    if(!hint){gtk_widget_hide(hint_row);return;}
    char *text=hint_text(hint);gtk_label_set_text(GTK_LABEL(hint_label),text);g_free(text);
    gtk_widget_set_visible(open_button,hint_can_open(hint));
    gtk_widget_set_visible(pin_button,hint_can_pin(hint));
    gtk_widget_set_sensitive(pin_button,!pinning&&!busy);
    gtk_widget_show(hint_row);
}
static void classify_done(GObject *source,GAsyncResult *result,gpointer data) {
    char *name=data,*out=NULL;GError *error=NULL;
    if(g_subprocess_communicate_utf8_finish(G_SUBPROCESS(source),result,&out,NULL,&error)&&g_subprocess_get_successful(G_SUBPROCESS(source))) {
        Hint *h=hint_parse(out);
        /* Only the package still selected (or just operated on) is shown. */
        const char *wanted=chosen?chosen->name:operated_name;
        if(h&&wanted&&!strcmp(h->package,name)&&!g_ascii_strcasecmp(wanted,name)){hint_free(hint);hint=h;hint_show();}
        else hint_free(h);
    }
    g_clear_error(&error);g_free(out);g_free(name);g_object_unref(source);
}
static void hint_request(const char *name) {
    if(!name||!g_hash_table_contains(installed,name)){hint_free(hint);hint=NULL;hint_show();return;}
    if(hint&&!strcmp(hint->package,name)){hint_show();}
    GError *error=NULL;
    GSubprocess *probe=g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE|G_SUBPROCESS_FLAGS_STDERR_SILENCE,&error,"/nix/bin/nix","classify",name,NULL);
    if(!probe){g_clear_error(&error);return;}
    g_subprocess_communicate_utf8_async(probe,NULL,NULL,classify_done,g_strdup(name));
}
static void open_program(GtkButton *button,gpointer unused) {
    (void)button;(void)unused;if(!hint_can_open(hint))return;
    const char *runtime="/nix/profile/bin/brook-run";
    char *with_runtime[]={(char*)runtime,hint->command,NULL},*direct[]={hint->command,NULL};
    GError *error=NULL;
    if(!g_spawn_async(NULL,access(runtime,X_OK)==0?with_runtime:direct,NULL,G_SPAWN_STDOUT_TO_DEV_NULL|G_SPAWN_STDERR_TO_DEV_NULL,NULL,NULL,NULL,&error)) {
        gtk_label_set_text(GTK_LABEL(status),error->message);g_error_free(error);return;
    }
    char *text=g_strdup_printf("Starting %s…",hint->program?hint->program:hint->package);
    gtk_label_set_text(GTK_LABEL(status),text);g_free(text);
}
static void pin_done(GObject *source,GAsyncResult *result,gpointer data) {
    char *name=data,*out=NULL,*err=NULL;GError *error=NULL;
    gboolean ok=g_subprocess_communicate_utf8_finish(G_SUBPROCESS(source),result,&out,&err,&error)&&g_subprocess_get_successful(G_SUBPROCESS(source));
    pinning=FALSE;
    const char *message=ok?"Added to the launcher.":error?error->message:err&&*err?err:"Could not add it to the launcher.";
    char *text=g_strstrip(g_strdup(message));gtk_label_set_text(GTK_LABEL(status),text);g_free(text);
    g_clear_error(&error);g_free(out);g_free(err);g_object_unref(source);
    hint_request(name);g_free(name);hint_show();
}
static void pin_program(GtkButton *button,gpointer unused) {
    (void)button;(void)unused;if(!hint_can_pin(hint)||pinning||busy||geteuid()!=1000)return;
    GError *error=NULL;
    GSubprocess *pin=g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE|G_SUBPROCESS_FLAGS_STDERR_PIPE,&error,"/nix/bin/nix","launcher-add",hint->package,NULL);
    if(!pin){gtk_label_set_text(GTK_LABEL(status),error->message);g_error_free(error);return;}
    pinning=TRUE;hint_show();
    g_subprocess_communicate_utf8_async(pin,NULL,NULL,pin_done,g_strdup(hint->package));
}

static gboolean valid_name(const char *s) {
    if (!*s || strlen(s)>255 || *s=='-') return FALSE;
    for (;*s;++s) if (!(g_ascii_isalnum(*s)||strchr("+._-",*s))) return FALSE;
    return TRUE;
}
static Package *package_new(const char *name,const char *version,const char *description,gboolean available) {
    Package *p=g_new0(Package,1);
    p->name=g_strdup(name);p->version=g_utf8_make_valid(version,-1);
    p->description=g_utf8_make_valid(description,-1);p->available=available;
    char *joined=g_strconcat(p->name," ",p->description,NULL);p->search=g_ascii_strdown(joined,-1);g_free(joined);
    return p;
}
static void package_free(gpointer data) {
    Package *p=data;g_free(p->name);g_free(p->version);g_free(p->description);g_free(p->search);g_free(p);
}
/* Read-only discovery does not invoke the installer or launch a shell. */
static GHashTable *read_installed(GError **error) {
    GHashTable *table=g_hash_table_new_full(g_str_hash,g_str_equal,g_free,g_free);
    FILE *f=fopen(manifest_path,"r");
    if (!f) {
        if(errno!=ENOENT)g_set_error(error,G_FILE_ERROR,g_file_error_from_errno(errno),"Cannot read installed packages: %s",strerror(errno));
        return table;
    }
    char *line=NULL;size_t size=0;ssize_t n;
    while((n=getline(&line,&size,f))>=0) {
        if(n>16383 || !n || line[n-1]!='\n'){g_set_error_literal(error,G_FILE_ERROR,G_FILE_ERROR_INVAL,"Installed package manifest has an incomplete row.");break;}
        if(n==1 || line[0]=='#')continue;
        char *version=strchr(line,'\t'),*store=version?strchr(version+1,'\t'):NULL;
        if(!version||!store){g_set_error_literal(error,G_FILE_ERROR,G_FILE_ERROR_INVAL,"Installed package manifest is malformed.");break;}
        *version++=0;*store=0;
        if(!valid_name(line)){g_set_error_literal(error,G_FILE_ERROR,G_FILE_ERROR_INVAL,"Installed package name is invalid.");break;}
        g_hash_table_replace(table,g_strdup(line),g_utf8_make_valid(version,-1));
    }
    if(ferror(f) && !*error)g_set_error(error,G_FILE_ERROR,g_file_error_from_errno(errno),"Cannot read installed packages: %s",strerror(errno));
    free(line);fclose(f);return table;
}
static void load_catalog(GTask *task,gpointer source,gpointer data,GCancellable *cancel) {
    (void)source;(void)data;(void)cancel;
    FILE *f=fopen(index_path,"r");
    if(!f){g_task_return_new_error(task,G_FILE_ERROR,g_file_error_from_errno(errno),"Cannot open package index: %s",strerror(errno));return;}
    GPtrArray *items=g_ptr_array_new_with_free_func(package_free);
    GHashTable *seen=g_hash_table_new(g_str_hash,g_str_equal);
    char *line=NULL;size_t size=0;ssize_t n;GError *error=NULL;
    while((n=getline(&line,&size,f))>=0) {
        if(n>16383 || !n || line[n-1]!='\n'){g_set_error_literal(&error,G_FILE_ERROR,G_FILE_ERROR_INVAL,"Package index has an incomplete or oversized row.");break;}
        line[n-1]=0;
        if(n==1 || line[0]=='#')continue;
        char *version=strchr(line,'\t'),*store=version?strchr(version+1,'\t'):NULL,*description=store?strchr(store+1,'\t'):NULL;
        if(!description){g_set_error_literal(&error,G_FILE_ERROR,G_FILE_ERROR_INVAL,"Package index is malformed.");break;}
        *version++=0;*store++=0;*description++=0;
        char *main_program=strchr(description,'\t');if(main_program)*main_program=0; /* optional fifth column */
        if(!valid_name(line)||strchr(store,'/')){g_set_error_literal(&error,G_FILE_ERROR,G_FILE_ERROR_INVAL,"Package index contains an invalid name.");break;}
        if(g_hash_table_contains(seen,line))continue;
        Package *p=package_new(line,version,description,TRUE);g_ptr_array_add(items,p);g_hash_table_add(seen,p->name);
    }
    if(ferror(f)&&!error)g_set_error(&error,G_FILE_ERROR,g_file_error_from_errno(errno),"Cannot read package index: %s",strerror(errno));
    free(line);fclose(f);
    if(!error) {
        GHashTable *current=read_installed(&error);GHashTableIter it;gpointer name,version;
        g_hash_table_iter_init(&it,current);
        while(!error&&g_hash_table_iter_next(&it,&name,&version))if(!g_hash_table_contains(seen,name))g_ptr_array_add(items,package_new(name,version,"Installed locally; not in this package index",FALSE));
        g_hash_table_unref(current);
    }
    g_hash_table_unref(seen);
    if(error){g_ptr_array_unref(items);g_task_return_error(task,error);}
    else g_task_return_pointer(task,items,(GDestroyNotify)g_ptr_array_unref);
}
static void controls(void) {
    gboolean present=chosen&&g_hash_table_contains(installed,chosen->name),allowed=geteuid()==1000&&!busy;
    gtk_widget_set_sensitive(install_button,allowed&&chosen&&chosen->available);
    gtk_button_set_label(GTK_BUTTON(install_button),present?"Repair":"Install");
    gtk_widget_set_sensitive(remove_button,allowed&&present);
    gtk_widget_set_sensitive(cancel_button,busy&&!waited&&!cancel_sent);
    if(pin_button)gtk_widget_set_sensitive(pin_button,allowed&&!pinning);
}
static void selection_changed(GtkTreeSelection *selection,gpointer unused) {
    (void)unused;GtkTreeModel *m=NULL;GtkTreeIter it;chosen=NULL;
    if(gtk_tree_selection_get_selected(selection,&m,&it))gtk_tree_model_get(m,&it,4,&chosen,-1);
    controls();
    if(chosen)hint_request(chosen->name);
}
static gboolean filter_batch(gpointer unused) {
    (void)unused;
    for(unsigned done=0;done<400&&scan_at<catalog->len;++done,++scan_at) {
        Package *p=g_ptr_array_index(catalog,scan_at);
        const char *version=g_hash_table_lookup(installed,p->name);
        if(gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(only_installed))&&!version)continue;
        if(!strstr(p->search,query))continue;
        if(matches++>=RESULT_LIMIT)continue;
        GtkTreeIter it;gtk_list_store_append(model,&it);
        gtk_list_store_set(model,&it,0,p->name,1,version?version:p->version,2,version?"Installed":"Available",3,p->description,4,p,-1);
    }
    if(scan_at<catalog->len)return G_SOURCE_CONTINUE;
    filter_idle=0;
    if(!busy&&!operation_finished) {
        char *text=g_strdup_printf("%u matching packages%s · %u installed%s",matches,matches>RESULT_LIMIT?" (showing first 200; refine search)":"",g_hash_table_size(installed),geteuid()==1000?"":" · browse only: launch as brook to install");
        gtk_label_set_text(GTK_LABEL(status),text);g_free(text);
    }
    return G_SOURCE_REMOVE;
}
static void filter_changed(GtkWidget *widget,gpointer unused) {
    (void)unused;if(!catalog)return;
    if(widget)operation_finished=FALSE;
    if(filter_idle)g_source_remove(filter_idle);
    gtk_list_store_clear(model);chosen=NULL;controls();
    g_free(query);query=g_ascii_strdown(gtk_entry_get_text(GTK_ENTRY(search)),-1);
    scan_at=matches=0;filter_idle=g_idle_add(filter_batch,NULL);
}
static void catalog_ready(GObject *source,GAsyncResult *result,gpointer unused) {
    (void)source;(void)unused;GError *error=NULL;
    catalog=g_task_propagate_pointer(G_TASK(result),&error);
    if(catalog) {
        GHashTable *current=read_installed(&error);
        if(!error){g_hash_table_unref(installed);installed=current;filter_changed(NULL,NULL);}
        else g_hash_table_unref(current);
    }
    gtk_spinner_stop(GTK_SPINNER(spinner));
    if(error){gtk_label_set_text(GTK_LABEL(status),error->message);g_error_free(error);}
}
static void finish_operation(void) {
    if(!waited||!drained)return;
    GError *error=NULL;GHashTable *current=read_installed(&error);
    if(!error){g_hash_table_unref(installed);installed=current;}else g_hash_table_unref(current);
    busy=FALSE;operation_finished=TRUE;g_clear_object(&child);gtk_spinner_stop(GTK_SPINNER(spinner));
    filter_changed(NULL,NULL);
    /* Keep the result visible even after the result list finishes filtering. */
    char *message=error?g_strdup(error->message):output_error?g_strdup(output_error):child_status==130?g_strdup("Installation cancelled. Completed downloads remain cached."):g_strdup_printf(child_status==0?"Package operation completed. Installed state refreshed.":"Package operation failed (status %d). See details below; you can retry.",child_status);
    gtk_label_set_text(GTK_LABEL(status),message);g_free(message);g_clear_error(&error);controls();
    if(close_after_operation){gtk_widget_destroy(window);return;}
    hint_free(hint);hint=NULL;hint_show();
    if(child_status==0)hint_request(operated_name);
}
static void output_ready(GObject *source,GAsyncResult *result,gpointer unused) {
    (void)unused;GError *error=NULL;GBytes *bytes=g_input_stream_read_bytes_finish(G_INPUT_STREAM(source),result,&error);
    gsize size=0;const char *raw=bytes?g_bytes_get_data(bytes,&size):NULL;
    if(!size) {
        if(error){g_free(output_error);output_error=g_strdup(error->message);g_clear_error(&error);}
        if(bytes)g_bytes_unref(bytes);
        drained=TRUE;finish_operation();return;
    }
    char *text=g_utf8_make_valid(raw,(gssize)size);GtkTextBuffer *buffer=gtk_text_view_get_buffer(GTK_TEXT_VIEW(log_view));GtkTextIter end;
    gtk_text_buffer_get_end_iter(buffer,&end);gtk_text_buffer_insert(buffer,&end,text,-1);g_free(text);g_bytes_unref(bytes);
    int count=gtk_text_buffer_get_char_count(buffer);
    if(count>65536){GtkTextIter start,cut;gtk_text_buffer_get_start_iter(buffer,&start);gtk_text_buffer_get_iter_at_offset(buffer,&cut,count-65536);gtk_text_buffer_delete(buffer,&start,&cut);}
    gtk_text_buffer_get_end_iter(buffer,&end);gtk_text_view_scroll_to_iter(GTK_TEXT_VIEW(log_view),&end,0,FALSE,0,0);
    g_input_stream_read_bytes_async(G_INPUT_STREAM(source),4096,G_PRIORITY_DEFAULT,NULL,output_ready,NULL);
}
static void operation_waited(GObject *source,GAsyncResult *result,gpointer unused) {
    (void)unused;GError *error=NULL;
    gboolean ok=g_subprocess_wait_finish(G_SUBPROCESS(source),result,&error);
    child_status=ok&&g_subprocess_get_if_exited(G_SUBPROCESS(source))?g_subprocess_get_exit_status(G_SUBPROCESS(source)):128;
    g_clear_error(&error);waited=TRUE;controls();finish_operation();
}
/* Block the request across exec until nix installs its handler, so an early
 * button press cannot terminate a writer before it can clean up its lock. */
static void prepare_installer_child(gpointer unused) {
    (void)unused;sigset_t block;sigemptyset(&block);sigaddset(&block,SIGUSR1);
    sigprocmask(SIG_BLOCK,&block,NULL);
}
static void cancel_operation(GtkButton *button,gpointer unused) {
    (void)button;(void)unused;
    if(!busy||waited||cancel_sent)return;
    cancel_sent=TRUE;g_subprocess_send_signal(child,SIGUSR1);controls();
    gtk_label_set_text(GTK_LABEL(status),"Stopping safely… Finishing the current download or profile update.");
}
static void operate(GtkButton *button,gpointer unused) {
    (void)unused;if(!chosen||busy||geteuid()!=1000)return;
    gboolean removing=GTK_WIDGET(button)==remove_button;
    g_autofree char *name=g_strdup(chosen->name);
    g_free(operated_name);operated_name=g_strdup(name);
    GtkWidget *dialog=gtk_message_dialog_new(GTK_WINDOW(window),GTK_DIALOG_MODAL|GTK_DIALOG_DESTROY_WITH_PARENT,GTK_MESSAGE_QUESTION,GTK_BUTTONS_OK_CANCEL,"%s %s?",removing?"Remove":"Install or repair",name);
    gtk_window_set_title(GTK_WINDOW(dialog),"App Gallery");
    gtk_window_set_position(GTK_WINDOW(dialog),GTK_WIN_POS_CENTER_ON_PARENT);
    gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dialog),"%s",removing?"Remove this package from the shared desktop profile? Its downloaded files stay cached on disk.":"Install this package and its dependencies into the shared desktop profile?");
    int response=gtk_dialog_run(GTK_DIALOG(dialog));gtk_widget_destroy(dialog);if(response!=GTK_RESPONSE_OK)return;
    GError *error=NULL;
    GSubprocessLauncher *launcher=g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE|G_SUBPROCESS_FLAGS_STDERR_MERGE);
    g_subprocess_launcher_set_child_setup(launcher,prepare_installer_child,NULL,NULL);
    child=g_subprocess_launcher_spawn(launcher,&error,"/nix/bin/nix",removing?"remove":"install",name,NULL);
    g_object_unref(launcher);
    if(!child){gtk_label_set_text(GTK_LABEL(status),error->message);g_error_free(error);return;}
    g_clear_pointer(&output_error,g_free);
    busy=TRUE;waited=drained=operation_finished=cancel_sent=close_after_operation=FALSE;controls();gtk_spinner_start(GTK_SPINNER(spinner));
    gtk_text_buffer_set_text(gtk_text_view_get_buffer(GTK_TEXT_VIEW(log_view)),"",0);
    gtk_label_set_text(GTK_LABEL(status),"Working… Keep App Gallery open until the installer finishes.");
    g_input_stream_read_bytes_async(g_subprocess_get_stdout_pipe(child),4096,G_PRIORITY_DEFAULT,NULL,output_ready,NULL);
    g_subprocess_wait_async(child,NULL,operation_waited,NULL);
}
static gboolean close_requested(GtkWidget *widget,GdkEvent *event,gpointer unused) {
    (void)widget;(void)event;(void)unused;
    if(busy){close_after_operation=TRUE;cancel_operation(NULL,NULL);return TRUE;}
    return FALSE;
}

static gboolean release_startup_size(GtkWidget *widget,GdkEvent *event,gpointer unused) {
    (void)event;(void)unused;
    g_signal_handlers_disconnect_by_func(widget,release_startup_size,NULL);
    gtk_window_set_geometry_hints(GTK_WINDOW(widget),NULL,NULL,0);
    return FALSE;
}

int main(int argc,char **argv) {
    if(argc==4&&!strcmp(argv[1],"--check-catalog")) {
        index_path=argv[2];manifest_path=argv[3];
        GTask *task=g_task_new(NULL,NULL,NULL,NULL);load_catalog(task,NULL,NULL,NULL);
        GError *error=NULL;GPtrArray *items=g_task_propagate_pointer(task,&error);g_object_unref(task);
        if(!items){fprintf(stderr,"CATALOGCHECK FAIL %s\n",error->message);g_error_free(error);return 1;}
        unsigned available=0;for(guint i=0;i<items->len;++i)available+=((Package*)g_ptr_array_index(items,i))->available;
        printf("CATALOGCHECK PASS total=%u available=%u local=%u\n",items->len,available,items->len-available);g_ptr_array_unref(items);return 0;
    }

    if(argc==3&&!strcmp(argv[1],"--check-hint")) {
        /* Headless: render the post-install guidance for `nix classify` output. */
        char *text=NULL;GError *error=NULL;
        if(!g_file_get_contents(argv[2],&text,NULL,&error)){fprintf(stderr,"HINTCHECK FAIL %s\n",error->message);g_error_free(error);return 1;}
        Hint *h=hint_parse(text);g_free(text);
        if(!h){fprintf(stderr,"HINTCHECK FAIL malformed classification\n");return 1;}
        char *message=hint_text(h);
        printf("HINTCHECK text=%s open=%d add=%d\n",message,hint_can_open(h),hint_can_pin(h));
        g_free(message);hint_free(h);return 0;
    }

    g_set_prgname("brook-gallery");g_set_application_name("App Gallery");gtk_init(&argc,&argv);
    BrookGtkAppearance *appearance=brook_gtk_appearance_new(1);
    GtkCssProvider *style=gtk_css_provider_new();
    const char *gallery_css =
        ".app-gallery { font-size: 15px; }"
        ".gallery-sources { padding: 10px 18px; border-bottom: 1px solid @brook_line;"
        "  background-image: linear-gradient(to bottom, mix(@brook_raised, @brook_accent, 0.12), @brook_bg); }"
        ".gallery-sources stackswitcher button { padding: 5px 16px; font-weight: bold; }"
        ".gallery-sources stackswitcher button:checked { color: @brook_ink; border-color: @brook_accent; }"
        ".gallery-list-panel, .gallery-detail { border: 1px solid @brook_line; border-radius: 14px; }"
        ".gallery-list-panel, .gallery-app-list, .gallery-list-panel viewport { background-color: @brook_sunken; }"
        ".gallery-app-list row { margin: 3px 5px; border-radius: 10px; }"
        ".gallery-app-list row:selected, .gallery-app-list row:hover { background-color: @brook_selection; }"
        ".gallery-app-row { padding: 7px; }"
        ".gallery-app-name { font-weight: bold; }"
        ".gallery-app-summary { font-size: 13px; color: @brook_dim; }"
        ".gallery-detail, .gallery-detail viewport { background-color: @brook_raised; }"
        /* The gradient reaches the card's edges; its top corners follow the
         * card's (14 px radius less its 1 px border). */
        ".gallery-detail-card { padding: 20px; border-radius: 13px 13px 0 0; background-image: linear-gradient(to bottom,"
        "  mix(@brook_raised, @brook_accent, 0.10), @brook_raised 210px); }"
        ".gallery-detail-title { font-size: 27px; font-weight: bold; }"
        ".gallery-detail-summary { font-size: 16px; color: @brook_dim; }"
        ".gallery-preview { border-radius: 10px; padding: 4px; }"
        "tooltip.background { background-image: none; background-color: @brook_raised; border: 1px solid @brook_line;"
        "  border-radius: 8px; color: @brook_ink; }"
        "tooltip label { color: @brook_ink; }";
    gtk_css_provider_load_from_data(style,gallery_css,-1,NULL);
    gtk_style_context_add_provider_for_screen(gdk_screen_get_default(),GTK_STYLE_PROVIDER(style),
                                               GTK_STYLE_PROVIDER_PRIORITY_APPLICATION+2);
    g_object_unref(style);
    installed=g_hash_table_new_full(g_str_hash,g_str_equal,g_free,g_free);
    window=gtk_window_new(GTK_WINDOW_TOPLEVEL);gtk_window_set_title(GTK_WINDOW(window),"App Gallery");
    GdkDisplay *display=gtk_widget_get_display(window);
    GdkMonitor *monitor=gdk_display_get_primary_monitor(display);
    if (!monitor)
        monitor=gdk_display_get_monitor(display,0);
    GdkRectangle workarea={0,0,1160,820};
    if (monitor)
        gdk_monitor_get_workarea(monitor,&workarea);
    const int width=CLAMP(workarea.width-96,640,1080);
    const int height=CLAMP(workarea.height-136,440,710);
    gtk_window_set_default_size(GTK_WINDOW(window),width,height);
    if (GDK_IS_WAYLAND_DISPLAY(display)) {
        /* Send the startup size with the first xdg_toplevel commit. Restore
         * flexible sizing as soon as the compositor has mapped the window. */
        GdkGeometry startup={.min_width=width,.min_height=height,
                             .max_width=width,.max_height=height};
        gtk_window_set_geometry_hints(GTK_WINDOW(window),NULL,&startup,
                                      GDK_HINT_MIN_SIZE|GDK_HINT_MAX_SIZE);
        g_signal_connect(window,"map-event",G_CALLBACK(release_startup_size),NULL);
    }
    gtk_window_set_resizable(GTK_WINDOW(window),TRUE);
    gtk_widget_set_size_request(window,640,440);
    gtk_style_context_add_class(gtk_widget_get_style_context(window),"app-gallery");
    gtk_window_set_icon_name(GTK_WINDOW(window),"brook-gallery");
    g_signal_connect(window,"delete-event",G_CALLBACK(close_requested),NULL);g_signal_connect(window,"destroy",G_CALLBACK(gtk_main_quit),NULL);
    GtkWidget *layout=gtk_box_new(GTK_ORIENTATION_VERTICAL,0);
    gtk_container_add(GTK_CONTAINER(window),layout);
    GtkWidget *stack=gtk_stack_new();
    gtk_stack_set_hhomogeneous(GTK_STACK(stack),FALSE);
    gtk_stack_set_vhomogeneous(GTK_STACK(stack),FALSE);
    GtkWidget *sources=gtk_box_new(GTK_ORIENTATION_HORIZONTAL,0);
    gtk_style_context_add_class(gtk_widget_get_style_context(sources),"gallery-sources");
    GtkWidget *switcher=gtk_stack_switcher_new();
    gtk_stack_switcher_set_stack(GTK_STACK_SWITCHER(switcher),GTK_STACK(stack));
    gtk_box_pack_start(GTK_BOX(sources),switcher,FALSE,FALSE,0);
    gtk_box_pack_start(GTK_BOX(layout),sources,FALSE,FALSE,0);
    gtk_box_pack_start(GTK_BOX(layout),stack,TRUE,TRUE,0);
    GtkWidget *flathub=flathub_page_new();
    gtk_stack_add_titled(GTK_STACK(stack),flathub,"flathub","Flathub");
    GtkWidget *box=gtk_box_new(GTK_ORIENTATION_VERTICAL,12);gtk_container_set_border_width(GTK_CONTAINER(box),20);
    gtk_stack_add_titled(GTK_STACK(stack),box,"nix","Nix");
    gtk_widget_show(flathub);
    gtk_stack_set_visible_child_name(GTK_STACK(stack),"flathub");
    GtkWidget *heading=gtk_label_new("Apps for Brook");gtk_widget_set_halign(heading,GTK_ALIGN_START);gtk_box_pack_start(GTK_BOX(box),heading,FALSE,FALSE,0);
    GtkWidget *row=gtk_box_new(GTK_ORIENTATION_HORIZONTAL,12);gtk_box_pack_start(GTK_BOX(box),row,FALSE,FALSE,0);
    search=gtk_search_entry_new();gtk_entry_set_placeholder_text(GTK_ENTRY(search),"Search packages, editors, games…");gtk_box_pack_start(GTK_BOX(row),search,TRUE,TRUE,0);
    only_installed=gtk_check_button_new_with_label("Installed only");gtk_box_pack_start(GTK_BOX(row),only_installed,FALSE,FALSE,0);
    g_signal_connect(search,"search-changed",G_CALLBACK(filter_changed),NULL);g_signal_connect(only_installed,"toggled",G_CALLBACK(filter_changed),NULL);
    model=gtk_list_store_new(5,G_TYPE_STRING,G_TYPE_STRING,G_TYPE_STRING,G_TYPE_STRING,G_TYPE_POINTER);list=gtk_tree_view_new_with_model(GTK_TREE_MODEL(model));
    gtk_tree_view_set_tooltip_column(GTK_TREE_VIEW(list),3);
    const char *titles[]={"Package","Version","Status","Description"};
    for(int i=0;i<4;++i){GtkCellRenderer *renderer=gtk_cell_renderer_text_new();if(i==3)g_object_set(renderer,"ellipsize",PANGO_ELLIPSIZE_END,NULL);GtkTreeViewColumn *column=gtk_tree_view_column_new_with_attributes(titles[i],renderer,"text",i,NULL);gtk_tree_view_column_set_resizable(column,TRUE);if(i==3)gtk_tree_view_column_set_expand(column,TRUE);gtk_tree_view_append_column(GTK_TREE_VIEW(list),column);}
    GtkWidget *scroll=gtk_scrolled_window_new(NULL,NULL);gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll),GTK_POLICY_AUTOMATIC,GTK_POLICY_AUTOMATIC);gtk_container_add(GTK_CONTAINER(scroll),list);gtk_box_pack_start(GTK_BOX(box),scroll,TRUE,TRUE,0);
    g_signal_connect(gtk_tree_view_get_selection(GTK_TREE_VIEW(list)),"changed",G_CALLBACK(selection_changed),NULL);
    row=gtk_box_new(GTK_ORIENTATION_HORIZONTAL,12);gtk_box_pack_start(GTK_BOX(box),row,FALSE,FALSE,0);
    spinner=gtk_spinner_new();gtk_box_pack_start(GTK_BOX(row),spinner,FALSE,FALSE,0);
    status=gtk_label_new("Reading package catalog…");gtk_label_set_line_wrap(GTK_LABEL(status),TRUE);gtk_label_set_xalign(GTK_LABEL(status),0);gtk_box_pack_start(GTK_BOX(row),status,TRUE,TRUE,0);
    install_button=gtk_button_new_with_label("Install");remove_button=gtk_button_new_with_label("Remove");gtk_box_pack_start(GTK_BOX(row),install_button,FALSE,FALSE,0);gtk_box_pack_start(GTK_BOX(row),remove_button,FALSE,FALSE,0);
    cancel_button=gtk_button_new_with_label("Stop");gtk_box_pack_start(GTK_BOX(row),cancel_button,FALSE,FALSE,0);
    g_signal_connect(cancel_button,"clicked",G_CALLBACK(cancel_operation),NULL);
    g_signal_connect(install_button,"clicked",G_CALLBACK(operate),NULL);g_signal_connect(remove_button,"clicked",G_CALLBACK(operate),NULL);
    hint_row=gtk_box_new(GTK_ORIENTATION_HORIZONTAL,12);gtk_box_pack_start(GTK_BOX(box),hint_row,FALSE,FALSE,0);
    hint_label=gtk_label_new("");gtk_label_set_line_wrap(GTK_LABEL(hint_label),TRUE);gtk_label_set_xalign(GTK_LABEL(hint_label),0);gtk_label_set_selectable(GTK_LABEL(hint_label),TRUE);
    gtk_box_pack_start(GTK_BOX(hint_row),hint_label,TRUE,TRUE,0);
    open_button=gtk_button_new_with_label("Open");pin_button=gtk_button_new_with_label("Add to launcher");
    gtk_box_pack_start(GTK_BOX(hint_row),open_button,FALSE,FALSE,0);gtk_box_pack_start(GTK_BOX(hint_row),pin_button,FALSE,FALSE,0);
    g_signal_connect(open_button,"clicked",G_CALLBACK(open_program),NULL);g_signal_connect(pin_button,"clicked",G_CALLBACK(pin_program),NULL);
    GtkWidget *expander=gtk_expander_new("Installer details");gtk_box_pack_start(GTK_BOX(box),expander,FALSE,FALSE,0);
    scroll=gtk_scrolled_window_new(NULL,NULL);gtk_widget_set_size_request(scroll,-1,140);gtk_container_add(GTK_CONTAINER(expander),scroll);
    log_view=gtk_text_view_new();gtk_text_view_set_editable(GTK_TEXT_VIEW(log_view),FALSE);gtk_text_view_set_monospace(GTK_TEXT_VIEW(log_view),TRUE);gtk_container_add(GTK_CONTAINER(scroll),log_view);
    controls();gtk_widget_show_all(window);gtk_widget_hide(hint_row);gtk_spinner_start(GTK_SPINNER(spinner));
    GTask *task=g_task_new(NULL,NULL,catalog_ready,NULL);g_task_run_in_thread(task,load_catalog);g_object_unref(task);
    gtk_main();brook_gtk_appearance_free(appearance);if(filter_idle)g_source_remove(filter_idle);if(catalog)g_ptr_array_unref(catalog);g_hash_table_unref(installed);g_free(query);g_free(output_error);g_free(operated_name);hint_free(hint);g_object_unref(model);return 0;
}
