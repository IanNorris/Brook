/* Exercise the actual commit handler and libwayland wire events. */
#include <assert.h>
#define main brook_waylandd_main
#include "waylandd.c"
#undef main
int main(void) {
    g_trace_frames = 1;
    {   /* The frame clock holds an absolute 60 Hz phase: time spent before
         * re-arming shortens the next delay, an overdue tick fires at once
         * and restarts the phase, and missed ticks are not replayed. */
        uint64_t d=0;
        assert(frame_clock_delay_ms(&d,1000000)==1 && d==1000000);
        assert(frame_clock_delay_ms(&d,1000000)==17 && d==1016667);
        assert(frame_clock_delay_ms(&d,1016667+9000)==8 && d==1033334);
        assert(frame_clock_delay_ms(&d,1033334+16667)==1 && d==1050001);
        assert(frame_clock_delay_ms(&d,5000000)==1 && d==5000000);
        d=9000000;assert(frame_clock_delay_ms(&d,1000)==1 && d==1000);
        uint64_t total=0;d=0;
        for(int i=0;i<60;++i){total+=(uint64_t)frame_clock_delay_ms(&d,2000000+total*1000);}
        assert(total>=984 && total<=1002);
    }
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    struct wl_display *display=wl_display_create();
    struct wl_client *client=wl_client_create(display,sockets[0]);
    assert(display && client);
    struct wl_event_loop *loop=wl_display_get_event_loop(display);
    g_frame_timer=wl_event_loop_add_timer(loop,frame_clock_tick,NULL);
    assert(g_frame_timer);
    assert(wl_event_source_timer_update(g_frame_timer,16)==0);
    struct brook_surface surface={0};
    surface_tree_init(&surface);
    surface.wm_id=1;g_surfaces=&surface;
    uint32_t pixel=0xff112233,vfb=0;
    surface.vfb=&vfb;surface.vfb_w=surface.vfb_h=surface.vfb_stride=1;surface.scene_disabled=1;
    struct brook_image *mapped=image_snapshot((uint8_t *)&pixel,1,1,4,WL_SHM_FORMAT_ARGB8888);assert(mapped);
    assert(surface_tree_commit(&surface,mapped));image_unref(mapped);
    surface.resource=wl_resource_create(client,&wl_surface_interface,4,2);
    assert(surface.resource);
    wl_resource_set_user_data(surface.resource,&surface);
    /* A pending producer must preserve the published pixels and withhold its
     * callback, then publish and acknowledge once its retained image is ready. */
    struct brook_image *pending=image_snapshot((uint8_t *)&pixel,1,1,4,WL_SHM_FORMAT_ARGB8888);assert(pending);
    pending->pending_cpu=1;assert(surface_tree_commit(&surface,pending));
    vfb=0xffaabbcc;surface_frame(client,surface.resource,3);
    surface_commit(client,surface.resource);assert(vfb==0xffaabbcc);
    assert(wl_list_length(&surface.committed_frames)==1);
    assert(wl_event_loop_dispatch(loop,32)==0);
    assert(wl_list_length(&surface.committed_frames)==1);
    {   /* Status diagnostics name the withheld callback and its image. */
        char *json=NULL;size_t length=0;FILE *f=open_memstream(&json,&length);assert(f);
        surface_status_json(f,&surface,g_now_ms());fclose(f);
        assert(strstr(json,"\"frames\":{\"pending\":0,\"waiting\":0,\"committed\":1,"));
        assert(strstr(json,"\"state\":\"image_pending\""));
        assert(strstr(json,"\"current_image\":{\"size\":[1,1],\"view\":[1,1],\"pending_cpu\":1,"));
        free(json);
    }
    pending->pending_cpu=0;assert(surface_repaint(&surface));assert(vfb==pixel);
    assert(wl_event_loop_dispatch(loop,32)==0);assert(wl_list_empty(&surface.committed_frames));
    wl_display_flush_clients(display);uint32_t pending_wire[32];
    assert(recv(sockets[1],pending_wire,sizeof(pending_wire),MSG_DONTWAIT)>0);
    image_unref(pending);
    struct client_latency *lat = latency_client(client);
    assert(lat && lat->pid == getpid() && lat->data.commit_to_done.hist.count == 1);
    assert(surface.latency.hist.count == 1 && surface.latency.worst.root_wm == 1);
    assert(lat->data.commit_to_done.worst.surface_object == 2);
    assert(lat->data.commit_to_done.worst.committed == 1);
    assert(lat->data.commit_to_done.worst.done_us == lat->data.last_done_us);
    {
        char *json = NULL;size_t length = 0;FILE *f = open_memstream(&json,&length);assert(f);
        latency_stats_json(f);assert(!fclose(f));
        assert(strstr(json,"\"latency\":{\"stats_epoch\":1,"));
        assert(strstr(json,"\"bucket_upper_ms\":[4,8,16,33,50,100,250,500,1000,null]"));
        assert(strstr(json,"\"commit_to_callback_done\":{\"count\":1,"));
        assert(strstr(json,"\"input_receive_to_queue\":{\"motion\":"));
        assert(strstr(json,"\"toplevels\":[{"));
        free(json);
    }
    surface.trace_requests=surface.trace_done=0;
    for(unsigned round=0;round<3;++round) {
        surface_frame(client,surface.resource,3+round);
        assert(wl_list_length(&surface.pending_frames)==1);
        assert(wl_event_loop_dispatch(loop,32)==0);
        wl_display_flush_clients(display);
        uint32_t wire[64];
        assert(recv(sockets[1],wire,sizeof(wire),MSG_DONTWAIT)==-1 && errno==EAGAIN);
        surface_commit(client,surface.resource);
        assert(wl_list_empty(&surface.pending_frames) && wl_list_length(&surface.committed_frames)==1);
        assert(wl_event_loop_dispatch(loop,32)==0);
        assert(wl_list_empty(&surface.committed_frames));
        wl_display_flush_clients(display);
        ssize_t bytes=recv(sockets[1],wire,sizeof(wire),MSG_DONTWAIT);
        assert(bytes>0);
        unsigned done=0;
        for(size_t i=0;i<(size_t)bytes/4;) {
            uint32_t object=wire[i],op=wire[i+1]&65535,size=wire[i+1]>>16;
            assert(size>=8 && i*4+size<=(size_t)bytes);
            if(object==3+round) {assert(op==WL_CALLBACK_DONE && size==12);++done;}
            i+=size/4;
        }
        assert(done==1);
        surface_commit(client,surface.resource);
        wl_display_flush_clients(display);
        assert(recv(sockets[1],wire,sizeof(wire),MSG_DONTWAIT)==-1 && errno==EAGAIN);
    }
    for(unsigned i=0;i<24;++i)surface_frame(client,surface.resource,6+i);
    assert(surface.trace_requests==27 && surface.trace_done==3 && !surface.trace_cancelled);
    assert(wl_list_length(&surface.pending_frames)==24);
    surface_commit(client,surface.resource);
    assert(wl_list_length(&surface.committed_frames)==24);
    surface_frame(client,surface.resource,30);
    assert(surface.trace_requests==28);
    int foreignSockets[2];
    assert(socketpair(AF_UNIX,SOCK_STREAM,0,foreignSockets)==0);
    struct wl_client *foreign=wl_client_create(display,foreignSockets[0]);
    assert(foreign);
    struct brook_seat_client first={.client=client}, second={.client=client}, other={.client=foreign};
    first.keyboard=wl_resource_create(client,&wl_keyboard_interface,5,31);
    second.keyboard=wl_resource_create(client,&wl_keyboard_interface,5,32);
    other.keyboard=wl_resource_create(foreign,&wl_keyboard_interface,5,2);
    assert(first.keyboard && second.keyboard && other.keyboard);
    first.pointer=wl_resource_create(client,&wl_pointer_interface,5,33);
    second.pointer=wl_resource_create(client,&wl_pointer_interface,5,34);
    other.pointer=wl_resource_create(foreign,&wl_pointer_interface,5,3);
    assert(first.pointer && second.pointer && other.pointer);
    other.next=&second;second.next=&first;g_seat_clients=&other;
    /* v1 clients also require exactly one post-map activation configure, even
     * when the client binds the seat twice. */
    surface.xdg_surface=wl_resource_create(client,&xdg_surface_interface,1,35);
    surface.xdg_toplevel=wl_resource_create(client,&xdg_toplevel_interface,1,36);
    assert(surface.xdg_surface && surface.xdg_toplevel);
    surface.xdg_initial_commit_done=1;
    surface.xdg_acked=1;
    wl_resource_set_user_data(surface.xdg_surface,&surface);
    surface.vfb_w=852;surface.vfb_h=652;surface.vfb_stride=852; // CSD shadow margins
    surface.vfb=calloc(852*652,4);assert(surface.vfb);
    struct brook_image *csd=image_snapshot((uint8_t *)surface.vfb,852,652,852*4,WL_SHM_FORMAT_ARGB8888);assert(csd);
    assert(surface_tree_commit(&surface,csd));image_unref(csd);
    xdg_surface_set_window_geometry(client,surface.xdg_surface,26,26,800,600);
    assert(surface.window_geometry_pending && surface.window_geometry_w==0);
    surface_commit(client,surface.resource);
    assert(!surface.window_geometry_pending && surface.window_geometry_w==800 && surface.window_geometry_h==600);
    /* A later uncommitted geometry must not alter a state-only configure. */
    xdg_surface_set_window_geometry(client,surface.xdg_surface,26,26,640,480);
    struct brook_wm_event event={.type=WM_EVT_FOCUS_GAINED};
    dispatch_window_event(&surface,&event,100);
    assert(first.kb_focus==&surface && second.kb_focus==&surface && !other.kb_focus);
    event.type=EVT_KEY_PRESS;event.scan=0x1e;
    dispatch_window_event(&surface,&event,101);
    event.type=EVT_KEY_RELEASE;
    dispatch_window_event(&surface,&event,102);
    event.type=EVT_MOUSE_SCROLL;event.scan=1;
    dispatch_window_event(&surface,&event,103);
    wl_display_flush_clients(display);
    uint32_t keysWire[128];
    ssize_t keysBytes=recv(sockets[1],keysWire,sizeof(keysWire),MSG_DONTWAIT);
    assert(keysBytes>0);
    unsigned enters[2]={0},keys[2]={0},axes[2]={0},activations=0,configures=0;
    for(size_t i=0;i<(size_t)keysBytes/4;) {
        uint32_t object=keysWire[i],op=keysWire[i+1]&65535,size=keysWire[i+1]>>16;
        assert(size>=8 && i*4+size<=(size_t)keysBytes);
        if(object==36 && op==XDG_TOPLEVEL_CONFIGURE) {
            assert(size==24 && keysWire[i+2]==800 && keysWire[i+3]==600);
            assert(keysWire[i+4]==4 && keysWire[i+5]==XDG_TOPLEVEL_STATE_ACTIVATED);
            ++activations;
        }
        if(object==35 && op==XDG_SURFACE_CONFIGURE) {
            assert(size==12 && keysWire[i+2]==surface.next_configure_serial);++configures;
        }
        if(object==31 || object==32) {
            if(op==WL_KEYBOARD_ENTER)++enters[object-31];
            if(op==WL_KEYBOARD_KEY)++keys[object-31];
        }
        if((object==33 || object==34) && op==WL_POINTER_AXIS) {
            assert(size==20 && (int32_t)keysWire[i+4]==wl_fixed_from_int(-10));
            ++axes[object-33];
        }
        i+=size/4;
    }
    assert(surface.toplevel_activated && surface.xdg_acked);
    assert(activations==1 && configures==1);
    assert(axes[0]==1 && axes[1]==1);
    assert(enters[0]==1 && enters[1]==1 && keys[0]==2 && keys[1]==2);
    assert(recv(foreignSockets[1],keysWire,sizeof(keysWire),MSG_DONTWAIT)==-1 && errno==EAGAIN);
    event.type=WM_EVT_FOCUS_LOST;dispatch_window_event(&surface,&event,103);
    assert(!first.kb_focus && !second.kb_focus && !other.kb_focus);
    assert(!surface.toplevel_activated);
    wl_display_flush_clients(display);
    keysBytes=recv(sockets[1],keysWire,sizeof(keysWire),MSG_DONTWAIT);assert(keysBytes>0);
    unsigned deactivations=0;configures=0;
    for(size_t i=0;i<(size_t)keysBytes/4;) {
        uint32_t object=keysWire[i],op=keysWire[i+1]&65535,size=keysWire[i+1]>>16;
        assert(size>=8 && i*4+size<=(size_t)keysBytes);
        if(object==36 && op==XDG_TOPLEVEL_CONFIGURE) {assert(size==20 && keysWire[i+4]==0);++deactivations;}
        if(object==35 && op==XDG_SURFACE_CONFIGURE)++configures;
        i+=size/4;
    }
    assert(deactivations==1 && configures==1);
    /* Repeated focus-lost must not manufacture another configure. */
    dispatch_window_event(&surface,&event,104);wl_display_flush_clients(display);
    assert(recv(sockets[1],keysWire,sizeof(keysWire),MSG_DONTWAIT)==-1 && errno==EAGAIN);

    /* Native maximize must be a protocol state, and focus changes must not
     * erase it. Wine ignores normal-state size suggestions by design. */
    event=(struct brook_wm_event){.type=WM_EVT_RESIZED,.x=1280,.y=720,.reserved=WM_RESIZE_MAXIMIZED};
    dispatch_window_event(&surface,&event,105);assert(surface.toplevel_maximized);
    event.type=WM_EVT_FOCUS_GAINED;dispatch_window_event(&surface,&event,106);
    wl_display_flush_clients(display);keysBytes=recv(sockets[1],keysWire,sizeof(keysWire),MSG_DONTWAIT);assert(keysBytes>0);
    unsigned maxConfigs=0;
    for(size_t i=0;i<(size_t)keysBytes/4;) {
        unsigned size=keysWire[i+1]>>16;assert(size>=8 && i*4+size<=(size_t)keysBytes);
        if(keysWire[i]==36 && (keysWire[i+1]&65535)==XDG_TOPLEVEL_CONFIGURE) {
            assert(keysWire[i+2]==1280 && keysWire[i+3]==720);
            unsigned count=keysWire[i+4]/4;int found=0;
            for(unsigned j=0;j<count;++j)if(keysWire[i+5+j]==XDG_TOPLEVEL_STATE_MAXIMIZED)found=1;
            assert(found);++maxConfigs;
        }
        i+=size/4;
    }
    assert(maxConfigs==2);
    /* Native fullscreen is the fullscreen state (never also maximized) at the
     * output size, and focus changes keep both. */
    event=(struct brook_wm_event){.type=WM_EVT_RESIZED,.x=1920,.y=1080,.reserved=WM_RESIZE_FULLSCREEN};
    dispatch_window_event(&surface,&event,105);assert(surface.toplevel_fullscreen && !surface.toplevel_maximized);
    event.type=WM_EVT_FOCUS_LOST;dispatch_window_event(&surface,&event,106);
    wl_display_flush_clients(display);keysBytes=recv(sockets[1],keysWire,sizeof(keysWire),MSG_DONTWAIT);assert(keysBytes>0);
    unsigned fullConfigs=0;
    for(size_t i=0;i<(size_t)keysBytes/4;) {
        unsigned size=keysWire[i+1]>>16;assert(size>=8 && i*4+size<=(size_t)keysBytes);
        if(keysWire[i]==36 && (keysWire[i+1]&65535)==XDG_TOPLEVEL_CONFIGURE) {
            assert(keysWire[i+2]==1920 && keysWire[i+3]==1080);
            unsigned count=keysWire[i+4]/4;int full=0,max=0;
            for(unsigned j=0;j<count;++j){full|=keysWire[i+5+j]==XDG_TOPLEVEL_STATE_FULLSCREEN;max|=keysWire[i+5+j]==XDG_TOPLEVEL_STATE_MAXIMIZED;}
            assert(full && !max);++fullConfigs;
        }
        i+=size/4;
    }
    assert(fullConfigs==2);
    event.type=WM_EVT_FOCUS_GAINED;dispatch_window_event(&surface,&event,106);
    wl_display_flush_clients(display);(void)recv(sockets[1],keysWire,sizeof(keysWire),MSG_DONTWAIT);
    event=(struct brook_wm_event){.type=WM_EVT_RESIZED,.x=800,.y=600};
    dispatch_window_event(&surface,&event,107);assert(!surface.toplevel_maximized && surface.configure_size_pending);
    xdg_surface_set_window_geometry(client,surface.xdg_surface,0,0,640,480);
    xdg_surface_ack_configure(client,surface.xdg_surface,surface.configure_size_serial);
    assert(surface.configure_size_pending);surface_commit(client,surface.resource);
    assert(!surface.configure_size_pending && surface.window_geometry_w==640 && surface.window_geometry_h==480);

    wl_display_flush_clients(display);keysBytes=recv(sockets[1],keysWire,sizeof(keysWire),MSG_DONTWAIT);assert(keysBytes>0);
    event=(struct brook_wm_event){.type=WM_EVT_RESIZED,.x=900,.y=700,.reserved=WM_RESIZE_RESIZING};
    dispatch_window_event(&surface,&event,108);uint32_t firstResize=surface.configure_size_serial;
    assert(surface.toplevel_resizing && surface.configure_size_pending);
    toplevel_set_activated(&surface,0);uint32_t focusedResize=surface.configure_size_serial;
    assert(focusedResize!=firstResize);
    xdg_surface_ack_configure(client,surface.xdg_surface,firstResize);surface_commit(client,surface.resource);
    assert(surface.toplevel_resizing && surface.configure_size_pending); // superseded ACK cannot finish
    event.x=960;event.y=720;dispatch_window_event(&surface,&event,109);
    xdg_surface_ack_configure(client,surface.xdg_surface,focusedResize);surface_commit(client,surface.resource);
    assert(surface.toplevel_resizing && surface.configure_size_pending);
    uint32_t finalResize=surface.configure_size_serial;
    xdg_surface_ack_configure(client,surface.xdg_surface,finalResize);
    xdg_surface_set_window_geometry(client,surface.xdg_surface,0,0,800,600); // valid smaller accepted size
    assert(surface.toplevel_resizing);surface_commit(client,surface.resource);
    assert(!surface.toplevel_resizing && !surface.configure_size_pending && surface.next_configure_serial!=finalResize);
    {   /* The configure handshake: newest sent serial vs the client's newest ack. */
        char *json=NULL;size_t length=0;FILE *f=open_memstream(&json,&length);assert(f);
        surface_status_json(f,&surface,g_now_ms());fclose(f);
        char expect[96];
        snprintf(expect,sizeof(expect),"\"configure\":{\"sent\":%u,\"acked\":%u,",surface.next_configure_serial,finalResize);
        assert(strstr(json,expect));assert(strstr(json,"\"size_pending\":0,"));
        const char *history=strstr(json,"\"configure_history\":[");
        assert(history);
        const char *ack=strstr(history,"\"event\":\"ack\"");
        const char *commit=ack ? strstr(ack,"\"event\":\"commit\"") : NULL;
        assert(commit && strstr(commit,"\"event\":\"configure\""));
        free(json);
    }
    {   /* The status history drops older entries and prints in event order. */
        for (unsigned i=1; i<=CONFIGURE_HISTORY_LIMIT+2; ++i)
            configure_history_add(&surface, CONFIGURE_ACK, i, 1000+i, 0, 0);
        char *json=NULL;size_t length=0;FILE *f=open_memstream(&json,&length);assert(f);
        configure_history_json(f,&surface,CONFIGURE_HISTORY_LIMIT+3);fclose(f);
        assert(!strstr(json,"\"serial\":1002,"));
        const char *oldest=strstr(json,"\"ms_ago\":16,\"serial\":1003,");
        assert(oldest && strstr(oldest,"\"ms_ago\":1,\"serial\":1018,"));
        free(json);
    }
    wl_display_flush_clients(display);keysBytes=recv(sockets[1],keysWire,sizeof(keysWire),MSG_DONTWAIT);assert(keysBytes>0);
    unsigned resizeConfigs=0;
    const unsigned expectedW[]={900,900,960,800},expectedH[]={700,700,720,600};
    for(size_t i=0;i<(size_t)keysBytes/4;) {
        unsigned size=keysWire[i+1]>>16;assert(size>=8 && i*4+size<=(size_t)keysBytes);
        if(keysWire[i]==36 && (keysWire[i+1]&65535)==XDG_TOPLEVEL_CONFIGURE) {
            assert(resizeConfigs<4 && keysWire[i+2]==expectedW[resizeConfigs] && keysWire[i+3]==expectedH[resizeConfigs]);
            unsigned count=keysWire[i+4]/4;int resizing=0;
            for(unsigned j=0;j<count;++j)if(keysWire[i+5+j]==XDG_TOPLEVEL_STATE_RESIZING)resizing=1;
            assert(resizing==(resizeConfigs<3));++resizeConfigs;
        }
        i+=size/4;
    }
    assert(resizeConfigs==4);

    assert(lat->data.done_to_commit.count);
    const uint64_t epoch = g_stats_epoch;
    char reset_dir[] = "latency-reset-test.XXXXXX";
    assert(mkdtemp(reset_dir));
    char marker[128];
    snprintf(marker,sizeof(marker),"%s/reset",reset_dir);
    assert(symlink("unrelated",marker)==0);
    latency_stats_check_reset(marker);
    assert(g_stats_epoch == epoch);
    assert(unlink(marker)==0);
    int fd = open(marker,O_CREAT|O_WRONLY,0600);
    assert(fd>=0 && close(fd)==0);
    latency_stats_check_reset(marker);
    assert(access(marker,F_OK)==-1 && errno==ENOENT);
    assert(g_stats_epoch == epoch + 1 && !lat->data.commit_to_done.hist.count &&
           !lat->data.done_to_commit.count && !surface.latency.hist.count);
    if (geteuid() != 0) {
        /* A read-only parent gives the unprivileged test the same unlink
         * failure as a root-owned request in the real sticky /tmp. */
        fd = open(marker,O_CREAT|O_WRONLY,0600);
        assert(fd>=0 && close(fd)==0 && chmod(reset_dir,0500)==0);
        latency_stats_check_reset(marker);
        assert(g_stats_epoch == epoch + 2 && access(marker,F_OK)==0);
        latency_stats_check_reset(marker);
        assert(g_stats_epoch == epoch + 2);
        struct timespec touched[2] = {{.tv_nsec=UTIME_OMIT}, {.tv_sec=200}};
        assert(utimensat(AT_FDCWD,marker,touched,0)==0);
        latency_stats_check_reset(marker);
        assert(g_stats_epoch == epoch + 3);
        latency_stats_check_reset(marker);
        assert(g_stats_epoch == epoch + 3);
        assert(chmod(reset_dir,0700)==0 && unlink(marker)==0);
    }
    assert(rmdir(reset_dir)==0);
    g_seat_clients=NULL;wl_client_destroy(foreign);close(foreignSockets[1]);
    wl_client_destroy(client);
    assert(surface.trace_done==3 && surface.trace_cancelled==25);
    assert(wl_list_empty(&surface.pending_frames) && wl_list_empty(&surface.committed_frames));
    bt_state_set(&surface.tree.current,NULL);bt_state_set(&surface.tree.latest,NULL);
    free(surface.vfb);free(surface.composite);
    g_surfaces=NULL;wl_display_destroy(display);close(sockets[1]);
    return 0;
}
