#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>
#include <xcb/dri3.h>
#include <xcb/present.h>
#include <xcb/xcb.h>

int main(void)
{
    struct stat render_node;
    if (stat("/dev/dri/renderD130", &render_node) || !S_ISCHR(render_node.st_mode))
        return 1;

    int screen;
    xcb_connection_t *connection = xcb_connect(NULL, &screen);
    int status = 1;
    if (xcb_connection_has_error(connection))
        goto disconnect;

    const xcb_query_extension_reply_t *dri3 = xcb_get_extension_data(connection, &xcb_dri3_id);
    const xcb_query_extension_reply_t *present = xcb_get_extension_data(connection, &xcb_present_id);
    if (!dri3 || !dri3->present || !present || !present->present)
        goto disconnect;

    xcb_dri3_query_version_reply_t *version = xcb_dri3_query_version_reply(
        connection, xcb_dri3_query_version(connection, 1, 2), NULL);
    const int supports_modifiers = version &&
        (version->major_version > 1 || (version->major_version == 1 && version->minor_version >= 2));
    free(version);
    if (!supports_modifiers)
        goto disconnect;

    xcb_screen_iterator_t root = xcb_setup_roots_iterator(xcb_get_setup(connection));
    for (int i = 0; i < screen && root.rem; ++i)
        xcb_screen_next(&root);
    if (!root.rem)
        goto disconnect;

    xcb_dri3_open_reply_t *reply = xcb_dri3_open_reply(
        connection, xcb_dri3_open(connection, root.data->root, 0), NULL);
    if (reply) {
        int *fds = xcb_dri3_open_reply_fds(connection, reply);
        if (reply->nfd == 1) {
            struct stat imported;
            if (!fstat(fds[0], &imported) && S_ISCHR(imported.st_mode) &&
                imported.st_rdev == render_node.st_rdev)
                status = 0;
        }
        for (unsigned i = 0; i < reply->nfd; ++i)
            close(fds[i]);
        free(reply);
    }

disconnect:
    xcb_disconnect(connection);
    return status;
}
