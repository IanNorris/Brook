/* Private XWM worker. Never opens DISPLAY: both connections are inherited from
 * waylandd's owned Xwayland launch. XCB reply waits occur only in this process,
 * while waylandd remains free to dispatch Xwayland's Wayland requests. */
#define _GNU_SOURCE
#include <xcb/xcb.h>
#include <xcb/composite.h>
#include <xcb/xcb_cursor.h>
#include <xcb/res.h>
#include <xcb/xinput.h>
#include <poll.h>
#include <stdlib.h>
#include <stdio.h>
#include <unistd.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <strings.h>
#include <time.h>
#include "input_preferences.h"
#include "xwm-wire.h"
#include "xwm-selection.h"
#include "xdnd-wire.h"
#include <xcb/xtest.h>

struct xwm_dnd_in {
    struct xclip transfer;
    uint64_t generation,deadline;
    xcb_window_t owner,source,proxy;
    xcb_atom_t types[3];
    uint32_t version,formats;
    int armed,visible,positioned,accept,wants_copy,released,drop_pending,drop_sent;
};
struct xwm_dnd {
    struct xclip transfer;
    struct xwm_dnd_in incoming;
    uint64_t next_incoming;
    xcb_atom_t type_list,incoming_property;
    int xtest;
    uint64_t generation,deadline;
    xcb_window_t target,proxy;
    xcb_atom_t selection,aware,proxy_property,enter,position,leave,drop,status,finished,copy,uri;
    uint32_t version,formats;
    int accepted,dropped;
};



struct window {
    struct window *next;
    struct bxwm_message state,last;
    uint64_t serial_high_water,activity;
    int scale_decided;
    xcb_window_t inferred_parent;
};
struct xwm {
    xcb_connection_t *xcb;
    xcb_window_t root,support;
    int control;
    uint64_t generation,next_identity;
    struct bxwm_stream stream;
    struct window *windows;
    xcb_atom_t serial,protocols,delete_window,take_focus,hints,transient,motif;
    xcb_atom_t utf8,name,supporting,supported,active,wm_state,window_type,dnd_icon;
    xcb_atom_t time_property,net_state,max_h,max_v,fullscreen,hidden,moveresize,change_state,net_pid;
    xcb_atom_t allowed_actions,actions[8];unsigned action_count;
    xcb_timestamp_t timestamp;
    uint32_t time_counter;
    struct bxwm_message pending_focus;
    int failed;
    /* Set by waylandd (BROOK_XWM_PROTOCOL/BROOK_XWM_SCALE). Protocol 1 is the
     * original wire use; 2 adds fullscreen requests and BXWM_SCALED windows,
     * which an older waylandd would reject as malformed. */
    int protocol;
    int app_ids;
    int client_pids; /* BROOK_XWM_CLIENT_PID=1: waylandd accepts BXWM_CLIENT_PID */
    /* BROOK_XWM_TRACE=1 (waylandd sets it for /etc/xwayland-input-trace):
     * log where X routes each button and key press. xi_opcode is XInput's
     * major opcode once raw events are selected on the root. */
    int trace;uint8_t xi_opcode;
    uint32_t scale,client_mask;
    uint32_t cursor_size,settings_serial;
    uint64_t cursor_next_ms;
    int cursor_live;
    xcb_screen_t *screen;
    const char *scaled_apps;
    uint32_t scaled_clients[64];
    unsigned scaled_client_count;
    uint64_t activity;
    struct xclip clip;   /* CLIPBOARD bridge (BROOK_XWM_CLIPBOARD_FD) */
    struct xwm_dnd dnd;
};
static xcb_atom_t atom(struct xwm *wm,const char *name) {
    xcb_intern_atom_reply_t *reply=xcb_intern_atom_reply(wm->xcb,
        xcb_intern_atom(wm->xcb,0,(uint16_t)strlen(name),name),NULL);
    if (!reply) return XCB_ATOM_NONE;
    xcb_atom_t result=reply->atom;free(reply);return result;
}
static xcb_get_property_reply_t *property(struct xwm *wm,xcb_window_t window,xcb_atom_t name,uint32_t words) {
    return xcb_get_property_reply(wm->xcb,xcb_get_property(wm->xcb,0,window,name,XCB_GET_PROPERTY_TYPE_ANY,0,words),NULL);
}
static uint32_t property_word(struct xwm *wm,xcb_window_t window,xcb_atom_t name,uint32_t fallback) {
    xcb_get_property_reply_t *reply=property(wm,window,name,1);uint32_t result=fallback;
    if (reply && reply->format==32 && xcb_get_property_value_length(reply)>=4)
        memcpy(&result,xcb_get_property_value(reply),4);
    free(reply);return result;
}
static int has_protocol(struct xwm *wm,xcb_window_t window,xcb_atom_t protocol) {
    xcb_get_property_reply_t *reply=property(wm,window,wm->protocols,256);int found=0;
    if (reply && reply->format==32) {
        uint32_t *values=xcb_get_property_value(reply);
        for (int i=0;i<xcb_get_property_value_length(reply)/4;++i) if (values[i]==protocol) found=1;
    }
    free(reply);return found;
}
static struct window *find(struct xwm *wm,xcb_window_t id) {
    for (struct window *w=wm->windows;w;w=w->next) if (w->state.window==id) return w;
    return NULL;
}
#include "xwm-dnd.h"
static int emit(struct xwm *wm,const struct bxwm_message *message) {
    int result=bxwm_enqueue(&wm->stream,message) && bxwm_flush(wm->control,&wm->stream)>=0;
    if (!result) wm->failed=1;
    return result;
}
static int publish(struct xwm *wm,struct window *w) {
    if (!memcmp(&w->state,&w->last,sizeof(w->state))) return 1;
    // No geometry yet (track() before a successful refresh, e.g. an unmap first): the compositor
    // has nothing to place, and a 0x0 window message is invalid on the wire.
    if (w->state.type==BXWM_WINDOW && (!w->state.width || !w->state.height)) return 1;
    if (!emit(wm,&w->state)) return 0;
    w->last=w->state;return 1;
}
/* WM_CLASS is "instance\0class\0". List entries are comma separated and
 * match either name case-insensitively; "*" matches every client. */
static int class_listed(const char *list,const char *value,size_t length) {
    const char *names[2]={NULL,NULL};size_t lengths[2]={0,0};
    for (size_t start=0,i=0;i<2 && start<length;++i) {
        const char *end=memchr(value+start,0,length-start);
        size_t n=end?(size_t)(end-(value+start)):length-start;
        names[i]=value+start;lengths[i]=n;start+=n+1;
    }
    for (const char *p=list;p && *p;) {
        while (*p==' ' || *p==',') ++p;
        size_t n=strcspn(p,",");
        while (n && p[n-1]==' ') --n;
        if (n==1 && *p=='*') return 1;
        for (unsigned i=0;i<2;++i)
            if (n && names[i] && lengths[i]==n && !strncasecmp(names[i],p,n)) return 1;
        p+=n;
    }
    return 0;
}
static uint32_t client_key(struct xwm *wm,xcb_window_t window) { return window&~wm->client_mask; }
/* Once, when a window is first mapped: is it presented scaled by the system?
 * A listed WM_CLASS marks its whole X client, so later menus and tooltips
 * (which often carry no WM_CLASS) follow their application. */
static void decide_scale(struct xwm *wm,struct window *w) {
    if (w->scale_decided) {
        if ((w->state.flags&(BXWM_SCALED|BXWM_OVERRIDE))!=(BXWM_SCALED|BXWM_OVERRIDE)) return;
    }
    else {
        w->scale_decided=1;
        if (wm->protocol<2 || wm->scale<2 || !wm->scaled_apps || !*wm->scaled_apps) return;
        uint32_t key=client_key(wm,w->state.window);int scaled=0;
        for (unsigned i=0;i<wm->scaled_client_count;++i) if (wm->scaled_clients[i]==key) scaled=1;
        if (!scaled) {
            xcb_get_property_reply_t *reply=property(wm,w->state.window,XCB_ATOM_WM_CLASS,64);
            if (reply && reply->format==8 && xcb_get_property_value_length(reply)>0)
                scaled=class_listed(wm->scaled_apps,xcb_get_property_value(reply),
                    (size_t)xcb_get_property_value_length(reply));
            free(reply);
            if (scaled && wm->scaled_client_count<sizeof(wm->scaled_clients)/sizeof(wm->scaled_clients[0]))
                wm->scaled_clients[wm->scaled_client_count++]=key;
        }
        if (!scaled) return;
        w->state.flags|=BXWM_SCALED;
        if (!(w->state.flags&BXWM_OVERRIDE)) return;
    }
    // Each map of a scaled popup re-anchors to the client's active window.
    struct window *best=NULL;uint32_t key=client_key(wm,w->state.window);
    for (struct window *other=wm->windows;other;other=other->next)
        if (other!=w && client_key(wm,other->state.window)==key &&
            (other->state.flags&(BXWM_MAPPED|BXWM_OVERRIDE|BXWM_SCALED))==(BXWM_MAPPED|BXWM_SCALED) &&
            (!best || other->activity>best->activity)) best=other;
    w->inferred_parent=best?best->state.window:XCB_WINDOW_NONE;
}
/* ICCCM WM_CLASS is two terminated strings, instance followed by class.
 * Use the class when present and report removal as an empty identity. */
static int publish_app_id(struct xwm *wm,struct window *w) {
    if (!wm->app_ids || (w->state.flags&(BXWM_MAPPED|BXWM_OVERRIDE))!=BXWM_MAPPED) return 1;
    struct bxwm_message message=w->state;
    message.type=BXWM_APP_ID;
    memset(message.title,0,sizeof(message.title));
    xcb_get_property_reply_t *reply=property(wm,w->state.window,XCB_ATOM_WM_CLASS,64);
    if (reply && reply->type==XCB_ATOM_STRING && reply->format==8 && !reply->bytes_after) {
        const char *value=xcb_get_property_value(reply);
        const size_t size=xcb_get_property_value_length(reply);
        const char *instance_end=memchr(value,0,size);
        if (instance_end && (size_t)(instance_end+1-value)<size) {
            const char *klass=instance_end+1;
            const char *end=memchr(klass,0,size-(size_t)(klass-value));
            if (end) {
                const size_t length=*klass ? (size_t)(end-klass) : (size_t)(instance_end-value);
                if (length<sizeof(message.title)) memcpy(message.title,*klass?klass:value,length);
            }
        }
    }
    free(reply);
    return emit(wm,&message);
}
/* The X client's process: X-Resource reports the server's own peer
 * credentials; _NET_WM_PID is the client's claim, used only as a fallback.
 * Either only lets launch feedback recognise this window's launch. */
static uint32_t client_pid(struct xwm *wm,xcb_window_t window) {
    xcb_res_client_id_spec_t spec={.client=window,.mask=XCB_RES_CLIENT_ID_MASK_LOCAL_CLIENT_PID};
    xcb_res_query_client_ids_reply_t *ids=xcb_res_query_client_ids_reply(wm->xcb,
        xcb_res_query_client_ids(wm->xcb,1,&spec),NULL);
    uint32_t pid=0;
    if (ids) {
        for (xcb_res_client_id_value_iterator_t it=xcb_res_query_client_ids_ids_iterator(ids);it.rem;
             xcb_res_client_id_value_next(&it))
            if ((it.data->spec.mask&XCB_RES_CLIENT_ID_MASK_LOCAL_CLIENT_PID) &&
                xcb_res_client_id_value_value_length(it.data)==1)
                pid=*xcb_res_client_id_value_value(it.data);
        free(ids);
    }
    if (!pid && wm->net_pid) pid=property_word(wm,window,wm->net_pid,0);
    return pid<=65535?pid:0;
}
static int refresh(struct xwm *wm,struct window *w) {
    xcb_get_geometry_reply_t *geometry=xcb_get_geometry_reply(wm->xcb,xcb_get_geometry(wm->xcb,w->state.window),NULL);
    xcb_get_window_attributes_reply_t *attributes=xcb_get_window_attributes_reply(wm->xcb,
        xcb_get_window_attributes(wm->xcb,w->state.window),NULL);
    if (!geometry || !attributes) { free(geometry);free(attributes);return 1; }
    if (geometry->border_width) {
        uint32_t zero=0;
        xcb_configure_window(wm->xcb,w->state.window,XCB_CONFIG_WINDOW_BORDER_WIDTH,&zero);
    }
    w->state.x=geometry->x;w->state.y=geometry->y;
    w->state.width=geometry->width;w->state.height=geometry->height;
    const unsigned was_mapped=w->state.flags&BXWM_MAPPED;
    int newly_mapped=0;
    w->state.flags=(w->state.flags&(BXWM_MAXIMIZED|BXWM_MINIMIZED|BXWM_FULLSCREEN|BXWM_SCALED))|
        (attributes->override_redirect?BXWM_OVERRIDE:0)|
        (attributes->map_state!=XCB_MAP_STATE_UNMAPPED?BXWM_MAPPED:0)|BXWM_INPUT;
    free(geometry);free(attributes);
    if ((w->state.flags&BXWM_OVERRIDE) && wm->window_type && wm->dnd_icon) {
        xcb_get_property_reply_t *type=property(wm,w->state.window,wm->window_type,1);
        if (type && type->type==XCB_ATOM_ATOM && type->format==32 &&
            xcb_get_property_value_length(type)==4 &&
            *(const xcb_atom_t *)xcb_get_property_value(type)==wm->dnd_icon)
            w->state.flags|=BXWM_DND_ICON;
        free(type);
    }
    xcb_get_property_reply_t *hints=property(wm,w->state.window,wm->hints,9);
    if (hints && hints->format==32 && xcb_get_property_value_length(hints)>=8) {
        uint32_t *values=xcb_get_property_value(hints);
        if ((values[0]&1) && !values[1]) w->state.flags&=~BXWM_INPUT;
    }
    free(hints);
    // Only an explicit, well-formed decorations=0 request suppresses native
    // chrome. Keep ordinary and malformed/no-hint windows server-decorated.
    xcb_get_property_reply_t *motif=property(wm,w->state.window,wm->motif,5);
    if (motif && motif->type==wm->motif && motif->format==32 &&
        xcb_get_property_value_length(motif)>=12) {
        uint32_t *values=xcb_get_property_value(motif);
        if ((values[0]&2) && values[2]==0) w->state.flags|=BXWM_CLIENT_CHROME;
    }
    free(motif);
    if ((w->state.flags&BXWM_MAPPED) && !was_mapped) {
        w->activity=++wm->activity;newly_mapped=1;
        decide_scale(wm,w);
    }
    uint32_t parent=property_word(wm,w->state.window,wm->transient,0);
    // A scaled client's menus and tooltips rarely name a transient parent but
    // are positioned in that client's 1x coordinates; anchor them to its
    // most recently active window so waylandd can map them consistently.
    if (!parent && (w->state.flags&(BXWM_SCALED|BXWM_OVERRIDE))==(BXWM_SCALED|BXWM_OVERRIDE))
        parent=w->inferred_parent;
    if (parent!=w->state.parent) w->state.parent_identity=0;
    w->state.parent=parent;
    struct window *parent_window=find(wm,parent);
    if (!w->state.parent_identity && parent_window) w->state.parent_identity=parent_window->state.identity;
    xcb_get_property_reply_t *title=property(wm,w->state.window,wm->name,16);
    if (!title || title->format!=8 || !xcb_get_property_value_length(title)) {
        free(title);title=property(wm,w->state.window,XCB_ATOM_WM_NAME,16);
    }
    memset(w->state.title,0,sizeof(w->state.title));
    if (title && title->format==8) {
        size_t length=(size_t)xcb_get_property_value_length(title);
        if (length>=sizeof(w->state.title)) length=sizeof(w->state.title)-1;
        memcpy(w->state.title,xcb_get_property_value(title),length);
    }
    free(title);
    if (!publish(wm,w)) return 0;
    if (newly_mapped)
        fprintf(stderr,"[brook-xwm] map 0x%x %ux%u%+d%+d flags=0x%x parent=0x%x \"%.40s\"\n",w->state.window,
                w->state.width,w->state.height,w->state.x,w->state.y,w->state.flags,w->state.parent,w->state.title);
    if (newly_mapped && !publish_app_id(wm,w)) return 0;
    if (newly_mapped && wm->client_pids && !(w->state.flags&BXWM_OVERRIDE)) {
        uint32_t pid=client_pid(wm,w->state.window);
        if (pid) {
            struct bxwm_message message=w->state;message.type=BXWM_CLIENT_PID;message.x=(int32_t)pid;
            return emit(wm,&message);
        }
    }
    return 1;
}
static struct window *track(struct xwm *wm,xcb_window_t id) {
    struct window *w=find(wm,id);if (w) return w;
    if (!id || id==wm->root || id==wm->support || wm->next_identity==UINT64_MAX) return NULL;
    xcb_query_tree_reply_t *tree=xcb_query_tree_reply(wm->xcb,xcb_query_tree(wm->xcb,id),NULL);
    if (!tree || tree->parent!=wm->root) { free(tree);return NULL; }free(tree);
    xcb_get_window_attributes_reply_t *attributes=xcb_get_window_attributes_reply(wm->xcb,xcb_get_window_attributes(wm->xcb,id),NULL);
    if (!attributes || attributes->_class==XCB_WINDOW_CLASS_INPUT_ONLY) { free(attributes);return NULL; }
    free(attributes);
    w=calloc(1,sizeof(*w));if (!w) { wm->failed=1;return NULL; }
    w->state=(struct bxwm_message){.version=BXWM_VERSION,.type=BXWM_WINDOW,
        .generation=wm->generation,.identity=++wm->next_identity,.window=id};
    w->next=wm->windows;wm->windows=w;
    for (struct window *child=w->next;child;child=child->next) {
        if (child->state.parent==id && !child->state.parent_identity) {
            child->state.parent_identity=w->state.identity;
            if (!publish(wm,child)) { errno=ENOBUFS;return NULL; }
        }
    }
    uint32_t mask=XCB_EVENT_MASK_PROPERTY_CHANGE|XCB_EVENT_MASK_STRUCTURE_NOTIFY;
    if (wm->trace) mask|=XCB_EVENT_MASK_FOCUS_CHANGE;
    xcb_change_window_attributes(wm->xcb,id,XCB_CW_EVENT_MASK,&mask);
    return w;
}
static void protocol_message(struct xwm *wm,xcb_window_t window,xcb_atom_t protocol,xcb_timestamp_t timestamp) {
    xcb_client_message_event_t event={.response_type=XCB_CLIENT_MESSAGE,.format=32,
        .window=window,.type=wm->protocols};
    event.data.data32[0]=protocol;event.data.data32[1]=timestamp;
    xcb_send_event(wm->xcb,0,window,XCB_EVENT_MASK_NO_EVENT,(const char *)&event);
}
/* Replace the atoms in `atoms` (all present or all absent) within
 * _NET_WM_STATE. Preserve states owned by the client or other policies.
 * Refuse to rewrite a malformed or truncated property rather than silently
 * discarding it. */
static int update_net_state(struct xwm *wm,xcb_window_t window,const xcb_atom_t *atoms,size_t n,int present) {
    xcb_get_property_reply_t *reply=property(wm,window,wm->net_state,4096);
    // A client may have destroyed the X window while its configure was queued.
    if(!reply)return !xcb_connection_has_error(wm->xcb);
    if(reply->bytes_after || (reply->type!=XCB_ATOM_NONE &&
       (reply->type!=XCB_ATOM_ATOM || reply->format!=32))) {free(reply);return 1;}
    const size_t count=(size_t)xcb_get_property_value_length(reply)/sizeof(xcb_atom_t);
    xcb_atom_t *states=malloc((count+n)*sizeof(*states));
    if(!states){free(reply);return 0;}
    const xcb_atom_t *old=xcb_get_property_value(reply);size_t used=0;
    for(size_t i=0;i<count;++i) {
        int listed=0;
        for(size_t j=0;j<n;++j)if(old[i]==atoms[j])listed=1;
        if(!listed)states[used++]=old[i];
    }
    if(present && used+n>4096){free(states);free(reply);return 1;}
    if(present)for(size_t j=0;j<n;++j)states[used++]=atoms[j];
    xcb_change_property(wm->xcb,XCB_PROP_MODE_REPLACE,window,wm->net_state,XCB_ATOM_ATOM,32,(uint32_t)used,states);
    free(states);free(reply);return 1;
}
static int initial_fullscreen(struct xwm *wm,xcb_window_t window) {
    xcb_get_property_reply_t *reply=property(wm,window,wm->net_state,4096);int found=0;
    if (reply && reply->type==XCB_ATOM_ATOM && reply->format==32) {
        const xcb_atom_t *atoms=xcb_get_property_value(reply);
        for (int i=0;i<xcb_get_property_value_length(reply)/4;++i) if (atoms[i]==wm->fullscreen) found=1;
    }
    free(reply);return found;
}
/* ICCCM 4.1.2.3 WM_NORMAL_HINTS: flags, x, y, width, height, min_width,
 * min_height, max_width, max_height, ... PMinSize (16) gives the minimum,
 * else PBaseSize (8) stands in for it; PMaxSize (32) the maximum. A max
 * smaller than the min, or zero, is ignored rather than pinning the window. */
struct size_limits { uint32_t min_w,min_h,max_w,max_h; };
static struct size_limits size_limits(struct xwm *wm,xcb_window_t window) {
    struct size_limits l={0,0,0,0};
    xcb_get_property_reply_t *reply=property(wm,window,XCB_ATOM_WM_NORMAL_HINTS,18);
    if (reply && reply->format==32 && xcb_get_property_value_length(reply)>=9*4) {
        const uint32_t *v=xcb_get_property_value(reply);
        const int32_t *s=(const int32_t *)v;
        if ((v[0]&16) && s[5]>0 && s[6]>0) { l.min_w=(uint32_t)s[5];l.min_h=(uint32_t)s[6]; }
        else if ((v[0]&8) && xcb_get_property_value_length(reply)>=17*4 && s[15]>0 && s[16]>0) {
            l.min_w=(uint32_t)s[15];l.min_h=(uint32_t)s[16];
        }
        if ((v[0]&32) && s[7]>0 && s[8]>0) { l.max_w=(uint32_t)s[7];l.max_h=(uint32_t)s[8]; }
        if (l.max_w && l.max_w<l.min_w) l.max_w=0;
        if (l.max_h && l.max_h<l.min_h) l.max_h=0;
    }
    free(reply);return l;
}
/* Fit a native size (an interactive resize ends here) to the client's
 * limits. The edge that did not move stays put: a resize from the left or
 * top that ran below the minimum grows back towards the moved edge. The
 * published geometry then carries this configure's serial, so waylandd
 * resizes the native window to match. Maximized and fullscreen sizes are
 * the output's, not a resize, and are left alone. */
static void fit_size_limits(struct xwm *wm,const struct window *w,unsigned flags,uint32_t values[4]) {
    if (flags&(BXWM_MAXIMIZED|BXWM_FULLSCREEN|BXWM_MINIMIZED)) return;
    const struct size_limits l=size_limits(wm,w->state.window);
    int32_t x=(int32_t)values[0],y=(int32_t)values[1];uint32_t width=values[2],height=values[3];
    uint32_t fit_w=width,fit_h=height;
    if (l.min_w && fit_w<l.min_w) fit_w=l.min_w;
    if (l.max_w && fit_w>l.max_w) fit_w=l.max_w;
    if (l.min_h && fit_h<l.min_h) fit_h=l.min_h;
    if (l.max_h && fit_h>l.max_h) fit_h=l.max_h;
    if (fit_w==width && fit_h==height) return;
    const int64_t old_right=(int64_t)w->state.x+w->state.width,old_bottom=(int64_t)w->state.y+w->state.height;
    if (x!=w->state.x && (int64_t)x+width==old_right) x=(int32_t)(old_right-(int64_t)fit_w);
    if (y!=w->state.y && (int64_t)y+height==old_bottom) y=(int32_t)(old_bottom-(int64_t)fit_h);
    if (x<-32768 || x>32767 || y<-32768 || y>32767) return;
    values[0]=(uint32_t)x;values[1]=(uint32_t)y;values[2]=fit_w;values[3]=fit_h;
}
static int command(struct xwm *wm,const struct bxwm_message *message) {
    if (!bxwm_valid(message,wm->generation,0)) return 0;
    struct window *w=find(wm,message->window);
    /* A command queued before an XID was destroyed must never affect its reuse. */
    if (!w || w->state.identity!=message->identity) return 1;
    switch (message->type) {
    case BXWM_CONFIGURE: {
        w->state.configure_serial=message->configure_serial;
        unsigned state_mask=BXWM_MAXIMIZED|BXWM_MINIMIZED|BXWM_FULLSCREEN;
        unsigned changed=(w->state.flags^message->flags)&state_mask;
        if (changed) {
            w->state.flags=(w->state.flags&~state_mask)|(message->flags&state_mask);
            const xcb_atom_t maximized[]={wm->max_h,wm->max_v};
            if((changed&BXWM_MAXIMIZED) && !update_net_state(wm,message->window,maximized,2,(message->flags&BXWM_MAXIMIZED)!=0))return 0;
            if((changed&BXWM_FULLSCREEN) && !update_net_state(wm,message->window,&wm->fullscreen,1,(message->flags&BXWM_FULLSCREEN)!=0))return 0;
            if(wm->hidden && (changed&BXWM_MINIMIZED) &&
               !update_net_state(wm,message->window,&wm->hidden,1,(message->flags&BXWM_MINIMIZED)!=0))return 0;
            uint32_t state[]={(message->flags&BXWM_MINIMIZED)?3:1,XCB_WINDOW_NONE};
            xcb_change_property(wm->xcb,XCB_PROP_MODE_REPLACE,message->window,wm->wm_state,wm->wm_state,32,2,state);
        }
        uint32_t values[]={(uint32_t)message->x,(uint32_t)message->y,message->width,message->height};
        fit_size_limits(wm,w,message->flags,values);
        xcb_configure_window(wm->xcb,message->window,XCB_CONFIG_WINDOW_X|XCB_CONFIG_WINDOW_Y|
            XCB_CONFIG_WINDOW_WIDTH|XCB_CONFIG_WINDOW_HEIGHT,values);
        // ICCCM 4.1.5/4.2.3: tell the client its root-relative client-area
        // geometry even when the request changed nothing on the X side (a
        // real ConfigureNotify is generated only for an actual change). X
        // windows are never reparented here, so this matches the real one.
        xcb_configure_notify_event_t notify={.response_type=XCB_CONFIGURE_NOTIFY,
            .event=message->window,.window=message->window,.above_sibling=XCB_WINDOW_NONE,
            .x=(int16_t)values[0],.y=(int16_t)values[1],.width=(uint16_t)values[2],
            .height=(uint16_t)values[3],.border_width=0,.override_redirect=0};
        xcb_send_event(wm->xcb,0,message->window,XCB_EVENT_MASK_STRUCTURE_NOTIFY,(const char *)&notify);
        break;
    }
    case BXWM_FOCUS:
        w->activity=++wm->activity;
        // Brook already raised this native window. Keep X's hit-test order
        // aligned: changing keyboard focus alone leaves an overlapping X
        // sibling on top, so pointer events can reach the wrong application.
        {
            uint32_t above=XCB_STACK_MODE_ABOVE;
            xcb_configure_window(wm->xcb,message->window,XCB_CONFIG_WINDOW_STACK_MODE,&above);
            // Keep mapped override-redirect windows (menus, dropdowns,
            // tooltips) above it, in their stacking order, as Brook keeps
            // native popups above a newly focused window. The raise arrives
            // after the click that may have opened a menu; without this the
            // menu stays visible natively but X hit-tests its area to the
            // raised window beneath, so the menu ignores the pointer.
            xcb_query_tree_reply_t *tree=xcb_query_tree_reply(wm->xcb,xcb_query_tree(wm->xcb,wm->root),NULL);
            if (tree) {
                xcb_window_t *children=xcb_query_tree_children(tree);
                for (int i=0;i<xcb_query_tree_children_length(tree);++i) {
                    struct window *popup=find(wm,children[i]);
                    if (popup && popup!=w && (popup->state.flags&(BXWM_OVERRIDE|BXWM_MAPPED))==(BXWM_OVERRIDE|BXWM_MAPPED))
                        xcb_configure_window(wm->xcb,children[i],XCB_CONFIG_WINDOW_STACK_MODE,&above);
                }
                free(tree);
            }
        }
        // Obtain an X-server timestamp asynchronously. Brook monotonic time is
        // not in the X server's clock domain, and WM_TAKE_FOCUS forbids zero.
        wm->pending_focus=*message;++wm->time_counter;
        xcb_change_property(wm->xcb,XCB_PROP_MODE_REPLACE,wm->support,wm->time_property,XCB_ATOM_INTEGER,32,1,&wm->time_counter);
        break;
    case BXWM_CLOSE:
        if (has_protocol(wm,message->window,wm->delete_window)) protocol_message(wm,message->window,wm->delete_window,wm->timestamp);
        else xcb_kill_client(wm->xcb,message->window);
        break;
    default:return 0;
    }
    return xcb_flush(wm->xcb)>0;
}
/* Input tracing: XI2 raw button/key edges reach the root whatever window
 * X delivers them to. For each, log X's pointer position, the top-level
 * under it (X's own pick) and the X input focus. */
static void trace_select(struct xwm *wm) {
    const xcb_query_extension_reply_t *xi=xcb_get_extension_data(wm->xcb,&xcb_input_id);
    if (!xi || !xi->present) { fprintf(stderr,"[brook-xwm] trace: no XInput\n");return; }
    free(xcb_input_xi_query_version_reply(wm->xcb,xcb_input_xi_query_version(wm->xcb,2,2),NULL));
    struct { xcb_input_event_mask_t head;uint32_t mask; } mask={{XCB_INPUT_DEVICE_ALL_MASTER,1},
        XCB_INPUT_XI_EVENT_MASK_RAW_KEY_PRESS|XCB_INPUT_XI_EVENT_MASK_RAW_KEY_RELEASE|
        XCB_INPUT_XI_EVENT_MASK_RAW_BUTTON_PRESS|XCB_INPUT_XI_EVENT_MASK_RAW_BUTTON_RELEASE};
    xcb_input_xi_select_events(wm->xcb,wm->root,1,&mask.head);
    wm->xi_opcode=xi->major_opcode;
    xcb_get_geometry_reply_t *root=xcb_get_geometry_reply(wm->xcb,xcb_get_geometry(wm->xcb,wm->root),NULL);
    if (root) fprintf(stderr,"[brook-xwm] trace: X root %ux%u\n",root->width,root->height);
    free(root);
}
static void trace_event(struct xwm *wm,xcb_generic_event_t *generic) {
    const xcb_ge_generic_event_t *ge=(const void *)generic;
    if (ge->extension!=wm->xi_opcode) return;
    const char *kind;
    const char *edge;
    switch (ge->event_type) {
    case XCB_INPUT_RAW_BUTTON_PRESS: kind="button";edge="down";break;
    case XCB_INPUT_RAW_BUTTON_RELEASE: kind="button";edge="up";break;
    case XCB_INPUT_RAW_KEY_PRESS: kind="key";edge="down";break;
    case XCB_INPUT_RAW_KEY_RELEASE: kind="key";edge="up";break;
    default:return;
    }
    const xcb_input_raw_button_press_event_t *raw=(const void *)generic;
    xcb_query_pointer_reply_t *pointer=xcb_query_pointer_reply(wm->xcb,xcb_query_pointer(wm->xcb,wm->root),NULL);
    xcb_get_input_focus_reply_t *focus=xcb_get_input_focus_reply(wm->xcb,xcb_get_input_focus(wm->xcb),NULL);
    struct window *under=pointer?find(wm,pointer->child):NULL;
    /* Content-free: no key codes (they reveal what was typed) and no window titles.
     * Buttons keep their number; windows are identified by XID only. */
    fprintf(stderr,"[brook-xwm] trace %s %s %u time=%u device=%u source=%u root=%d,%d under=0x%x managed=%u focus=0x%x\n",
        kind,edge,kind[0]=='k'?0u:raw->detail,raw->time,raw->deviceid,raw->sourceid,
        pointer?pointer->root_x:-1,pointer?pointer->root_y:-1,pointer?pointer->child:0,
        under?1u:0u,focus?focus->focus:0);
    free(pointer);free(focus);
}
static int event(struct xwm *wm,xcb_generic_event_t *generic) {
    if (xwm_dnd_event(wm,generic) || xclip_event(wm->xcb,&wm->clip,generic)) return 1;
    unsigned type=generic->response_type&127;
    if (type==XCB_GE_GENERIC) { if (wm->trace) trace_event(wm,generic);return 1; }
    struct window *w=NULL;
    switch (type) {
    case XCB_FOCUS_IN:
    case XCB_FOCUS_OUT: {
        if (wm->trace) {
            const xcb_focus_in_event_t *e=(const void *)generic;
            fprintf(stderr,"[brook-xwm] trace Focus%s window=0x%x mode=%u detail=%u\n",
                type==XCB_FOCUS_IN?"In":"Out",e->event,e->mode,e->detail);
        }
        return 1;
    }
    case XCB_CREATE_NOTIFY: {
        xcb_create_notify_event_t *e=(void *)generic;
        if (e->parent==wm->root) w=track(wm,e->window);
        break;
    }
    case XCB_MAP_REQUEST: {
        xcb_map_request_event_t *e=(void *)generic;w=track(wm,e->window);
        if (w) {
            uint32_t state[]={1,XCB_WINDOW_NONE};
            xcb_change_property(wm->xcb,XCB_PROP_MODE_REPLACE,e->window,wm->wm_state,wm->wm_state,32,2,state);
            // EWMH _NET_WM_ALLOWED_ACTIONS: every native window operation.
            if (wm->allowed_actions && wm->action_count)
                xcb_change_property(wm->xcb,XCB_PROP_MODE_REPLACE,e->window,wm->allowed_actions,XCB_ATOM_ATOM,32,
                    wm->action_count,wm->actions);
        }
        // InputOnly windows do not get native presentation, but still need
        // their ordinary X11 map request honored (grabs/focus/event routing).
        xcb_map_window(wm->xcb,e->window);
        // EWMH: a withdrawn client sets _NET_WM_STATE itself before mapping
        // (SDL does this for fullscreen windows). Report the initial request,
        // including its absence, so the native side applies it before the
        // first frame and a remap without the atom leaves fullscreen.
        if (w && !refresh(wm,w)) return 0;
        if (w && wm->protocol>=2 && !(w->state.flags&BXWM_OVERRIDE)) {
            struct bxwm_message request=w->state;
            request.type=BXWM_FULLSCREEN_REQUEST;request.x=initial_fullscreen(wm,e->window);
            return emit(wm,&request);
        }
        return 1;
    }
    case XCB_MAP_NOTIFY:w=track(wm,((xcb_map_notify_event_t *)generic)->window);break;
    case XCB_UNMAP_NOTIFY: {
        w=find(wm,((xcb_unmap_notify_event_t *)generic)->window);
        if (w) {
            w->state.flags&=~BXWM_MAPPED;
            if (!publish(wm,w)) return 0;
            w->state.serial=0;
        }
        return 1;
    }
    case XCB_CONFIGURE_REQUEST: {
        xcb_configure_request_event_t *e=(void *)generic;
        uint32_t values[7];unsigned n=0;
        // A fullscreen window keeps the output geometry until the native side
        // leaves fullscreen. Deny the geometry part (ICCCM 4.1.5: answer with
        // a synthetic ConfigureNotify) but still honour restacking.
        struct window *full=find(wm,e->window);
        if (full && (full->state.flags&BXWM_FULLSCREEN) &&
            (e->value_mask&(XCB_CONFIG_WINDOW_X|XCB_CONFIG_WINDOW_Y|XCB_CONFIG_WINDOW_WIDTH|
                            XCB_CONFIG_WINDOW_HEIGHT|XCB_CONFIG_WINDOW_BORDER_WIDTH))) {
            xcb_configure_notify_event_t notify={.response_type=XCB_CONFIGURE_NOTIFY,
                .event=e->window,.window=e->window,.above_sibling=XCB_WINDOW_NONE,
                .x=(int16_t)full->state.x,.y=(int16_t)full->state.y,.width=(uint16_t)full->state.width,
                .height=(uint16_t)full->state.height,.border_width=0,.override_redirect=0};
            xcb_send_event(wm->xcb,0,e->window,XCB_EVENT_MASK_STRUCTURE_NOTIFY,(const char *)&notify);
            e->value_mask&=~(XCB_CONFIG_WINDOW_X|XCB_CONFIG_WINDOW_Y|XCB_CONFIG_WINDOW_WIDTH|
                             XCB_CONFIG_WINDOW_HEIGHT|XCB_CONFIG_WINDOW_BORDER_WIDTH);
        }
        if (e->value_mask&XCB_CONFIG_WINDOW_X) values[n++]=(uint32_t)e->x;
        if (e->value_mask&XCB_CONFIG_WINDOW_Y) values[n++]=(uint32_t)e->y;
        if (e->value_mask&XCB_CONFIG_WINDOW_WIDTH) values[n++]=e->width;
        if (e->value_mask&XCB_CONFIG_WINDOW_HEIGHT) values[n++]=e->height;
        if (e->value_mask&XCB_CONFIG_WINDOW_BORDER_WIDTH) values[n++]=0;
        if (e->value_mask&XCB_CONFIG_WINDOW_SIBLING) values[n++]=e->sibling;
        if (e->value_mask&XCB_CONFIG_WINDOW_STACK_MODE) values[n++]=e->stack_mode;
        xcb_configure_window(wm->xcb,e->window,e->value_mask,values);
        w=track(wm,e->window);break;
    }
    case XCB_CONFIGURE_NOTIFY:w=find(wm,((xcb_configure_notify_event_t *)generic)->window);break;
    case XCB_PROPERTY_NOTIFY: {
        xcb_property_notify_event_t *e=(void *)generic;
        if (e->window==wm->support && e->atom==wm->time_property && e->time) {
            wm->timestamp=e->time;
            struct bxwm_message focus=wm->pending_focus;wm->pending_focus.identity=0;
            w=find(wm,focus.window);
            if (focus.identity && w && w->state.identity==focus.identity && (w->state.flags&BXWM_MAPPED)) {
                if (w->state.flags&BXWM_INPUT)
                    xcb_set_input_focus(wm->xcb,XCB_INPUT_FOCUS_PARENT,focus.window,e->time);
                const int take_focus=has_protocol(wm,focus.window,wm->take_focus);
                if (take_focus) protocol_message(wm,focus.window,wm->take_focus,e->time);
                if (wm->trace) fprintf(stderr,"[brook-xwm] trace focus 0x%x input=%d take_focus=%d time=%u\n",
                    focus.window,(w->state.flags&BXWM_INPUT)!=0,take_focus,e->time);
                xcb_change_property(wm->xcb,XCB_PROP_MODE_REPLACE,wm->root,wm->active,XCB_ATOM_WINDOW,32,1,&focus.window);
                xcb_flush(wm->xcb);
            }
            return 1;
        }
        w=find(wm,e->window);
        if (w && e->atom==XCB_ATOM_WM_CLASS && !publish_app_id(wm,w)) return 0;
        if (w && e->atom==wm->transient) w->state.parent_identity=0;
        break;
    }
    case XCB_REPARENT_NOTIFY: {
        xcb_reparent_notify_event_t *e=(void *)generic;
        if (e->parent==wm->root) { w=track(wm,e->window);break; }
        struct window **link=&wm->windows;
        while (*link && (*link)->state.window!=e->window) link=&(*link)->next;
        if (!*link) return 1;
        w=*link;struct bxwm_message message=w->state;message.type=BXWM_DESTROY;
        *link=w->next;free(w);return emit(wm,&message);
    }
    case XCB_CLIENT_MESSAGE: {
        xcb_client_message_event_t *e=(void *)generic;
        if (e->format!=32) return 1;
        if (e->type==wm->active) {
            if (wm->trace)
                fprintf(stderr,"[brook-xwm] trace _NET_ACTIVE_WINDOW request window=0x%x source=%u time=%u current=0x%x handled=0\n",
                    e->window,e->data.data32[0],e->data.data32[1],e->data.data32[2]);
        }
#ifndef BROOK_XWM_TEST_SYNTHETIC_SERIAL
        // Xwayland delivers association events directly. XSendEvent sets the
        // high bit; ordinary X clients must not impersonate that association.
        if(e->type==wm->serial && (generic->response_type&0x80))return 1;
#endif
        w=track(wm,e->window);
        if (w && e->type==wm->serial) {
            uint64_t serial=(uint64_t)e->data.data32[0]|((uint64_t)e->data.data32[1]<<32);
            if (!serial || serial<=w->serial_high_water) return 1;
            w->state.serial=serial;w->serial_high_water=serial;
        } else if (w && !(w->state.flags&BXWM_OVERRIDE) && (w->state.flags&BXWM_MAPPED)) {
            struct bxwm_message request=w->state;
            if (e->type==wm->moveresize) {
                // EWMH: data.l[3] is the button driving the drag, 0 when the
                // client does not say. Chromium and Electron always send 0
                // for mouse drags (1 only for touch), GTK and Steam send 1.
                // The native drag follows the primary button until release;
                // other buttons, the keyboard variants (9, 10) and cancel
                // (11) have no native counterpart and are ignored: a drag
                // the native side began still ends on button release.
                const uint32_t direction=e->data.data32[2],button=e->data.data32[3];
                if (wm->trace || direction>8 || button>1)
                    fprintf(stderr,"[brook-xwm] moveresize 0x%x direction=%u button=%u%s\n",w->state.window,
                            direction,button,direction>8 || button>1?" ignored":"");
                if (direction>8 || button>1) return 1;
                request.type=direction==8?BXWM_BEGIN_MOVE:BXWM_BEGIN_RESIZE;
                request.x=(int32_t)direction;
            } else if (e->type==wm->change_state && e->data.data32[0]==3) request.type=BXWM_MINIMIZE;
            else if (wm->protocol>=2 && e->type==wm->net_state && e->data.data32[0]<=2 &&
                (e->data.data32[1]==wm->fullscreen || e->data.data32[2]==wm->fullscreen)) {
                request.type=BXWM_FULLSCREEN_REQUEST;request.x=(int32_t)e->data.data32[0];
            }
            else if (e->type==wm->net_state && e->data.data32[0]<=2 &&
                (e->data.data32[1]==wm->max_h || e->data.data32[1]==wm->max_v ||
                 e->data.data32[2]==wm->max_h || e->data.data32[2]==wm->max_v)) {
                request.type=BXWM_MAXIMIZE;request.x=(int32_t)e->data.data32[0];
            } else return 1;
            return emit(wm,&request);
        } else return 1;
        break;
    }
    case XCB_DESTROY_NOTIFY: {
        xcb_window_t id=((xcb_destroy_notify_event_t *)generic)->window;
        struct window **link=&wm->windows;
        while (*link && (*link)->state.window!=id) link=&(*link)->next;
        if (!*link) return 1;
        w=*link;struct bxwm_message message=w->state;message.type=BXWM_DESTROY;
        *link=w->next;free(w);return emit(wm,&message);
    }
    default:return 1;
    }
    return !w || refresh(wm,w);
}
/* "Apps scale themselves": the X screen stays at device pixels, so tell X
 * clients the scale the way GNOME/KDE sessions do. Xft.dpi (Qt, Xft, Tk via
 * the toolkit, Chromium) and Xcursor.size live in RESOURCE_MANAGER; GTK reads
 * Gdk/WindowScalingFactor and the unscaled font DPI from XSETTINGS. An
 * existing Xft.dpi (an earlier xrdb -merge) is left alone. */
static void xsettings_int(uint8_t *buffer,size_t *used,const char *name,int32_t value,uint32_t serial) {
    const uint16_t length=(uint16_t)strlen(name);
    buffer[*used]=0;buffer[*used+1]=0;memcpy(buffer+*used+2,&length,2);*used+=4;
    memcpy(buffer+*used,name,length);*used+=(length+3u)&~3u;
    memcpy(buffer+*used,&serial,4);memcpy(buffer+*used+4,&value,4);*used+=8;
}
static int publish_scale_hints(struct xwm *wm) {
    const uint32_t dpi=96*wm->scale,cursor=wm->cursor_size*wm->scale;
    xcb_atom_t resources=atom(wm,"RESOURCE_MANAGER");
    if (!resources) return 0;
    xcb_get_property_reply_t *old=property(wm,wm->root,resources,16384);
    if (!old) return 0;
    if (!old->bytes_after && (!old->format || old->format==8)) {
        const char *text=xcb_get_property_value(old);
        const size_t length=(size_t)xcb_get_property_value_length(old);
        char *merged=malloc(length+96);
        if (!merged) { free(old);return 0; }
        size_t used=0;
        for (size_t at=0;at<length;) {
            const char *line=text+at;
            const char *end=memchr(line,'\n',length-at);
            const size_t bytes=end?(size_t)(end+1-line):length-at;
            if (bytes<13 || memcmp(line,"Xcursor.size:",13)) {
                memcpy(merged+used,line,bytes);used+=bytes;
            }
            at+=bytes;
        }
        if (used && merged[used-1]!='\n') merged[used++]='\n';
        if (wm->scale>1 && !memmem(merged,used,"Xft.dpi:",8))
            used+=(size_t)snprintf(merged+used,96,"Xft.dpi:\t%u\n",dpi);
        used+=(size_t)snprintf(merged+used,48,"Xcursor.size:\t%u\n",cursor);
        xcb_change_property(wm->xcb,XCB_PROP_MODE_REPLACE,wm->root,resources,XCB_ATOM_STRING,8,(uint32_t)used,merged);
        free(merged);
    }
    free(old);

    xcb_atom_t selection=atom(wm,"_XSETTINGS_S0"),data=atom(wm,"_XSETTINGS_SETTINGS"),manager=atom(wm,"MANAGER");
    if (!selection || !data || !manager) return 0;
    xcb_get_selection_owner_reply_t *owner=xcb_get_selection_owner_reply(wm->xcb,
        xcb_get_selection_owner(wm->xcb,selection),NULL);
    if (!owner) return 0;
    const xcb_window_t current=owner->owner;
    free(owner);
    if (current!=XCB_WINDOW_NONE && current!=wm->support) return 1;

    uint8_t settings[256]={0};size_t used=12;
    const uint32_t count=4,serial=++wm->settings_serial;
    memcpy(settings+4,&serial,4);memcpy(settings+8,&count,4); // byte 0: LSBFirst
    xsettings_int(settings,&used,"Xft/DPI",(int32_t)(dpi*1024),1);
    xsettings_int(settings,&used,"Gdk/WindowScalingFactor",(int32_t)wm->scale,1);
    xsettings_int(settings,&used,"Gdk/UnscaledDPI",96*1024,1);
    xsettings_int(settings,&used,"Gtk/CursorThemeSize",(int32_t)cursor,serial);
    xcb_change_property(wm->xcb,XCB_PROP_MODE_REPLACE,wm->support,data,data,8,(uint32_t)used,settings);
    if (current!=XCB_WINDOW_NONE) return 1;
    xcb_set_selection_owner(wm->xcb,wm->support,selection,XCB_CURRENT_TIME);
    xcb_client_message_event_t announce={.response_type=XCB_CLIENT_MESSAGE,.format=32,
        .window=wm->root,.type=manager};
    announce.data.data32[0]=XCB_CURRENT_TIME;announce.data.data32[1]=selection;announce.data.data32[2]=wm->support;
    xcb_send_event(wm->xcb,0,wm->root,XCB_EVENT_MASK_STRUCTURE_NOTIFY,(const char *)&announce);
    return 1;
}
/* X windows without a cursor of their own inherit the root's, and the X
 * server's default root cursor is the core "X" glyph: rootless Xwayland
 * then shows it over most X11 windows. Give the root the desktop theme's
 * arrow, as other Xwayland window managers do. libxcb-cursor reads
 * Xcursor.theme/size from RESOURCE_MANAGER (written above for HiDPI) or
 * XCURSOR_THEME/XCURSOR_SIZE, and XCURSOR_PATH; without a theme it falls
 * back to the core cursor font's arrow, still not the "X". */
static void set_root_cursor(struct xwm *wm,xcb_screen_t *screen) {
    if (!getenv("XCURSOR_PATH")) setenv("XCURSOR_PATH","/nix/profile/share/icons",0);
    xcb_cursor_context_t *context=NULL;
    if (xcb_cursor_context_new(wm->xcb,screen,&context)<0 || !context) return;
    xcb_cursor_t cursor=xcb_cursor_load_cursor(context,"left_ptr");
    if (cursor!=XCB_CURSOR_NONE) {
        xcb_change_window_attributes(wm->xcb,wm->root,XCB_CW_CURSOR,&cursor);
        xcb_free_cursor(wm->xcb,cursor);
    }
    xcb_cursor_context_free(context);
}
static uint32_t read_cursor_preference(void) {
#ifdef BROOK_XWM_TEST_CURSOR_SOURCE
    const char *source=getenv("BROOK_XWM_CURSOR_FD");
    if (source) {
        uint32_t value;
        return pread(atoi(source),&value,sizeof(value),0)==sizeof(value)?value:0;
    }
#endif
    const long size=syscall(BROOK_SYS_INPUT_PREFERENCES,(long)BROOK_INPUT_PREF_CURSOR,0L,0L,0L,0L,0L);
    return size>=0 && size<=UINT32_MAX && brook_cursor_size_valid((uint32_t)size)?(uint32_t)size:0;
}
static int refresh_cursor_preference(struct xwm *wm) {
    if (!wm->cursor_live) return 1;
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC,&ts)) return 1;
    const uint64_t now=(uint64_t)ts.tv_sec*1000+ts.tv_nsec/1000000;
    if (now<wm->cursor_next_ms) return 1;
    wm->cursor_next_ms=now+100;
    const uint32_t size=read_cursor_preference();
    if (!brook_cursor_size_valid(size) || size==wm->cursor_size) return 1;
    wm->cursor_size=size;
    if (!publish_scale_hints(wm)) return 0;
    set_root_cursor(wm,wm->screen);
    return 1;
}
static int initialize(struct xwm *wm,int wm_fd) {
    wm->xcb=xcb_connect_to_fd(wm_fd,NULL);
    if (!wm->xcb || xcb_connection_has_error(wm->xcb)) return 0;
    xcb_screen_iterator_t screens=xcb_setup_roots_iterator(xcb_get_setup(wm->xcb));
    if (!screens.rem) return 0;
    wm->screen=screens.data;
    wm->root=screens.data->root;wm->client_mask=xcb_get_setup(wm->xcb)->resource_id_mask;
    // Rootless Xwayland only creates Wayland surfaces for manually redirected
    // X windows. Synthetic serial events in an Xvfb control cannot prove this.
    xcb_composite_query_version_reply_t *composite=xcb_composite_query_version_reply(wm->xcb,
        xcb_composite_query_version(wm->xcb,0,4),NULL);
    if (!composite || (!composite->major_version && composite->minor_version<1)) {
        free(composite);return 0;
    }
    free(composite);
    xcb_generic_error_t *redirect_error=xcb_request_check(wm->xcb,
        xcb_composite_redirect_subwindows_checked(wm->xcb,wm->root,XCB_COMPOSITE_REDIRECT_MANUAL));
    if (redirect_error) { free(redirect_error);return 0; }
    wm->serial=atom(wm,"WL_SURFACE_SERIAL");wm->protocols=atom(wm,"WM_PROTOCOLS");
    wm->delete_window=atom(wm,"WM_DELETE_WINDOW");wm->take_focus=atom(wm,"WM_TAKE_FOCUS");
    wm->hints=atom(wm,"WM_HINTS");wm->transient=atom(wm,"WM_TRANSIENT_FOR");
    wm->motif=atom(wm,"_MOTIF_WM_HINTS");
    wm->window_type=atom(wm,"_NET_WM_WINDOW_TYPE");
    wm->dnd_icon=atom(wm,"_NET_WM_WINDOW_TYPE_DND");
    wm->utf8=atom(wm,"UTF8_STRING");wm->name=atom(wm,"_NET_WM_NAME");
    wm->supporting=atom(wm,"_NET_SUPPORTING_WM_CHECK");wm->supported=atom(wm,"_NET_SUPPORTED");
    wm->active=atom(wm,"_NET_ACTIVE_WINDOW");wm->wm_state=atom(wm,"WM_STATE");
    wm->time_property=atom(wm,"_BROOK_XWM_TIME");
    wm->net_state=atom(wm,"_NET_WM_STATE");wm->max_h=atom(wm,"_NET_WM_STATE_MAXIMIZED_HORZ");
    wm->max_v=atom(wm,"_NET_WM_STATE_MAXIMIZED_VERT");wm->fullscreen=atom(wm,"_NET_WM_STATE_FULLSCREEN");wm->moveresize=atom(wm,"_NET_WM_MOVERESIZE");
    const char *throttle=getenv("BROOK_NV_GLASS_OCCLUDED_THROTTLE");
    if(throttle && !strcmp(throttle,"1"))wm->hidden=atom(wm,"_NET_WM_STATE_HIDDEN");
    wm->change_state=atom(wm,"WM_CHANGE_STATE");wm->net_pid=atom(wm,"_NET_WM_PID");
    if (!wm->serial || !wm->wm_state) return 0;
    uint32_t mask=XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT|XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY|XCB_EVENT_MASK_PROPERTY_CHANGE;
    xcb_generic_error_t *error=xcb_request_check(wm->xcb,xcb_change_window_attributes_checked(wm->xcb,wm->root,XCB_CW_EVENT_MASK,&mask));
    if (error) { free(error);return 0; }
    wm->support=xcb_generate_id(wm->xcb);
    uint32_t support_events=XCB_EVENT_MASK_PROPERTY_CHANGE;
    xcb_create_window(wm->xcb,XCB_COPY_FROM_PARENT,wm->support,wm->root,0,0,1,1,0,XCB_WINDOW_CLASS_INPUT_OUTPUT,XCB_COPY_FROM_PARENT,XCB_CW_EVENT_MASK,&support_events);
    xcb_change_property(wm->xcb,XCB_PROP_MODE_REPLACE,wm->root,wm->supporting,XCB_ATOM_WINDOW,32,1,&wm->support);
    xcb_change_property(wm->xcb,XCB_PROP_MODE_REPLACE,wm->support,wm->supporting,XCB_ATOM_WINDOW,32,1,&wm->support);
    xcb_change_property(wm->xcb,XCB_PROP_MODE_REPLACE,wm->support,wm->name,wm->utf8,8,9,"Brook XWM");
    wm->allowed_actions=atom(wm,"_NET_WM_ALLOWED_ACTIONS");
    static const char *const action_names[]={"_NET_WM_ACTION_MOVE","_NET_WM_ACTION_RESIZE",
        "_NET_WM_ACTION_MINIMIZE","_NET_WM_ACTION_MAXIMIZE_HORZ","_NET_WM_ACTION_MAXIMIZE_VERT",
        "_NET_WM_ACTION_CLOSE","_NET_WM_ACTION_FULLSCREEN"};
    for (unsigned i=0;i<sizeof(action_names)/sizeof(action_names[0]);++i) {
        if (i==6 && wm->protocol<2) break; // fullscreen requests are protocol 2
        xcb_atom_t action=atom(wm,action_names[i]);
        if (action) wm->actions[wm->action_count++]=action;
    }
    xcb_atom_t supported[17];uint32_t supported_count=0;
    const xcb_atom_t always[]={wm->supporting,wm->name,wm->active,wm->net_state,wm->max_h,wm->max_v,
        wm->moveresize,wm->allowed_actions};
    for (unsigned i=0;i<sizeof(always)/sizeof(always[0]);++i) if (always[i]) supported[supported_count++]=always[i];
    if (wm->protocol>=2) supported[supported_count++]=wm->fullscreen;
    if (wm->hidden) supported[supported_count++]=wm->hidden;
    for (unsigned i=0;i<wm->action_count;++i) supported[supported_count++]=wm->actions[i];
    xcb_change_property(wm->xcb,XCB_PROP_MODE_REPLACE,wm->root,wm->supported,XCB_ATOM_ATOM,32,
        supported_count,supported);
    wm->cursor_size=read_cursor_preference();
    wm->cursor_live=brook_cursor_size_valid(wm->cursor_size);
    if (!wm->cursor_live) wm->cursor_size=BROOK_CURSOR_SIZE_DEFAULT;
    if ((wm->cursor_live || wm->scale>1) && !publish_scale_hints(wm)) return 0;
    set_root_cursor(wm,screens.data);
    if (wm->trace) trace_select(wm);
    xcb_flush(wm->xcb);
    struct bxwm_message ready={.version=BXWM_VERSION,.type=BXWM_READY,.generation=wm->generation,
        .window=wm->root,.width=screens.data->width_in_pixels,.height=screens.data->height_in_pixels};
    return emit(wm,&ready);
}
static int number(const char *text,uint64_t *out) {
    if (!text || !*text) return 0;
    for (const char *p=text;*p;++p) if (*p<'0' || *p>'9') return 0;
    errno=0;char *end;*out=strtoull(text,&end,10);return !errno && !*end;
}
int main(int argc,char **argv) {
    uint64_t wm_fd,control,generation;
    if (argc!=4 || !number(argv[1],&wm_fd) || !number(argv[2],&control) || !number(argv[3],&generation) ||
        wm_fd>INT_MAX || control>INT_MAX || wm_fd==control || !generation ||
        fcntl((int)wm_fd,F_GETFD)<0 || fcntl((int)control,F_GETFD)<0) return 2;
    signal(SIGPIPE,SIG_IGN);
    struct xwm wm={.control=(int)control,.generation=generation,.protocol=1,.scale=1};
    const char *protocol=getenv("BROOK_XWM_PROTOCOL"),*scale=getenv("BROOK_XWM_SCALE");
    if (protocol && !strcmp(protocol,"2")) wm.protocol=2;
    const char *client_pids=getenv("BROOK_XWM_CLIENT_PID");
    wm.client_pids=client_pids && !strcmp(client_pids,"1");
    const char *app_ids=getenv("BROOK_XWM_APP_ID");
    wm.app_ids=app_ids && !strcmp(app_ids,"1");
    const char *trace=getenv("BROOK_XWM_TRACE");
    wm.trace=trace && !strcmp(trace,"1");
    if (scale && scale[0]>='1' && scale[0]<='4' && !scale[1]) wm.scale=(uint32_t)(scale[0]-'0');
    wm.scaled_apps=getenv("BROOK_XWAYLAND_SCALED_APPS");
    wm.clip.fd=-1;
    int success=initialize(&wm,(int)wm_fd);
    {
        uint64_t clip_fd;
        const char *clip=getenv("BROOK_XWM_CLIPBOARD_FD");
        if (success && clip && number(clip,&clip_fd) && clip_fd<=INT_MAX && fcntl((int)clip_fd,F_GETFD)>=0 &&
            (int)clip_fd!=(int)wm_fd && (int)clip_fd!=(int)control) {
            (void)fcntl((int)clip_fd,F_SETFD,FD_CLOEXEC);
            xclip_init(wm.xcb,&wm.clip,wm.root,(int)clip_fd);
            if (wm.clip.fd>=0) xwm_dnd_initialize(&wm);
            xcb_flush(wm.xcb);
        }
    }
    while (success && !wm.failed && !xcb_connection_has_error(wm.xcb)) {
        xcb_generic_event_t *e;
        unsigned work=0;
        while (work<64 && (e=xcb_poll_for_event(wm.xcb))) { ++work;success=event(&wm,e);free(e);if (!success) break; }
        if (!success || wm.failed) { success=0;break; }
        struct bxwm_message message;int result;
        unsigned commands=0;result=0;
        while (commands<64 && (result=bxwm_receive(wm.control,&wm.stream,&message))>0) {
            ++commands;
            if (!command(&wm,&message)) { success=0;break; }
        }
        if (result<0 || !success || bxwm_flush(wm.control,&wm.stream)<0) { success=0;break; }
        if (!refresh_cursor_preference(&wm) || xcb_flush(wm.xcb)<=0) { success=0;break; }
        // Synchronous replies above may have read other X events into XCB's
        // userspace queue. Service one before sleeping on the now-empty fd.
        if ((e=xcb_poll_for_queued_event(wm.xcb))) {
            success=event(&wm,e);free(e);continue;
        }
        xclip_service(wm.xcb,&wm.clip,xwm_dnd_command,&wm);
        xwm_dnd_service(&wm);
        if (xcb_flush(wm.xcb)<=0) { success=0;break; }
        if ((e=xcb_poll_for_queued_event(wm.xcb))) {
            success=event(&wm,e);free(e);continue;
        }
        if (work==64 || commands==64) continue;
        struct pollfd fds[2+3*(XCLIP_MAX_SERVES+2)]={{xcb_get_file_descriptor(wm.xcb),POLLIN,0},
            {wm.control,POLLIN|(wm.stream.count?POLLOUT:0),0}};
        unsigned nfds=2+xclip_poll_fds(&wm.clip,fds+2,XCLIP_MAX_SERVES+2);
        nfds+=xclip_io_fds(&wm.dnd.transfer,fds+nfds,XCLIP_MAX_SERVES+2);
        nfds+=xclip_io_fds(&wm.dnd.incoming.transfer,fds+nfds,XCLIP_MAX_SERVES+2);
        int timeout=wm.cursor_live?100:(wm.dnd.generation || wm.dnd.incoming.generation)?250:-1;
        const int clip_timeout=xclip_timeout_ms(&wm.clip);
        if (clip_timeout>=0 && (timeout<0 || clip_timeout<timeout)) timeout=clip_timeout;
        if (poll(fds,nfds,timeout)<0 && errno!=EINTR) { success=0;break; }
        if ((fds[0].revents|fds[1].revents)&(POLLERR|POLLHUP|POLLNVAL)) { success=0;break; }
    }
    if (wm.failed || (wm.xcb && xcb_connection_has_error(wm.xcb))) success=0;
    while (wm.windows) { struct window *w=wm.windows;wm.windows=w->next;free(w); }
    if (wm.xcb) xcb_disconnect(wm.xcb);
    close(wm.control);return success?0:1;
}
