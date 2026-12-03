/* Included after brook_surface and the owned-window syscall helpers. */

static int glass_body_toplevel(const struct brook_surface *s)
{
    return s->role == 1 && s->xdg_toplevel && !s->subsurface_parent && !s->is_cursor;
}

static void glass_body_effective(struct brook_surface *s, uint32_t effective)
{
    if (s->glass_body_effective == effective) return;
    s->glass_body_effective = effective;
    if (s->glass_body_resource)
        brook_glass_surface_v1_send_state(s->glass_body_resource, effective);
}

static long glass_body_owned(const struct brook_surface *s, uint32_t operation, uint32_t flags)
{
    if (!s->wm_id || !s->glass_body_window_identity) return -1;
    return syscall(BROOK_SYS_WM_GLASS_BODY, (long)operation, (long)BROOK_GLASS_BODY_VERSION,
                   (long)s->wm_id, (long)s->glass_body_window_identity, (long)flags, 0L);
}

static void glass_body_clear(struct brook_surface *s)
{
    if (s->glass_body_flags)
        (void)glass_body_owned(s, BROOK_GLASS_BODY_SET, 0);
    s->glass_body_flags = 0;
    s->glass_body_pending = 0;
    s->glass_body_staged = 0;
    glass_body_effective(s, BROOK_GLASS_BODY_NONE);
}

static void glass_body_commit(struct brook_surface *s, int has_image)
{
    if (!s->glass_body_staged) return;
    if (!glass_body_toplevel(s)) {
        /* A role selected after get_surface can still be ineligible. */
        if (s->role) glass_body_clear(s);
        return;
    }
    if (!has_image || !s->xdg_acked || !s->wm_id) return;
    const uint32_t flags = s->glass_body_pending;
    s->glass_body_staged = 0;
    if (flags == s->glass_body_flags) {
        if (!flags) glass_body_effective(s, BROOK_GLASS_BODY_NONE);
        return;
    }
    if (!s->glass_body_window_identity) {
        BrookWindowState state = {0};
        if (wm_read_geometry(s->wm_id, &state))
            s->glass_body_window_identity = state.incarnation;
    }
    if (glass_body_owned(s, BROOK_GLASS_BODY_SET, flags) == 0 || !flags)
        s->glass_body_flags = flags;
    if (!flags || s->glass_body_effective != BROOK_GLASS_BODY_EFFECTIVE)
        glass_body_effective(s, flags ? BROOK_GLASS_BODY_OPAQUE : BROOK_GLASS_BODY_NONE);
}

static void glass_body_poll(void)
{
    static uint32_t previous;
    const uint32_t now = g_now_ms();
    if ((uint32_t)(now - previous) < 100) return;
    previous = now;
    for (struct brook_surface *s = g_surfaces; s; s = s->next) {
        if (!s->glass_body_resource || !s->glass_body_flags) continue;
        const long state = glass_body_owned(s, BROOK_GLASS_BODY_STATUS, 0);
        glass_body_effective(s, state == BROOK_GLASS_BODY_EFFECTIVE
                                ? BROOK_GLASS_BODY_EFFECTIVE : BROOK_GLASS_BODY_OPAQUE);
    }
}
