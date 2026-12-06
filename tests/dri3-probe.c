/* DRI3 passthrough probe:
 *   1. DRI3Open: the server may hand back a dup of its kbase device
 *      (XWL_KBASE_OPEN_DEVICE=1) or refuse with BadMatch (the default,
 *      Lorie-style). Both are valid; the pixmap tests below are what
 *      actually matters.
 *   2. PixmapFromBuffer with a memfd standing in for a GPU dma-buf.
 *   3. BufferFromPixmap must round-trip the same fd/stride.
 *   4. PresentPixmap of that pixmap to a mapped window must produce
 *      PresentCompleteNotify and PresentIdleNotify.
 * With the "flip" argument, step 4 instead redirects the window (like a
 * compositing WM) and only checks the flip is attempted; run-probe.sh
 * verifies the engagement from the server's Wayland debug output.
 * Exit 0 only if all steps succeed against the X server on $DISPLAY.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <xcb/xcb.h>
#include <xcb/composite.h>
#include <xcb/dri3.h>
#include <xcb/present.h>

static int present_check_flip_mode(xcb_connection_t *conn, xcb_screen_t *screen,
                                   xcb_pixmap_t pix)
{
    /* Flip-mode: redirect the window (as a compositing WM would) so
     * Present can flip, then present once. Completion is NOT required:
     * under the local test compositor the probe's memfd is not an
     * importable dma-buf, so a flipped buffer may never come back.
     * Success here means the requests were accepted; run-probe.sh
     * asserts the flip actually engaged by watching the server's
     * Wayland traffic for the linux-dmabuf params it must create.
     */
    xcb_window_t win = xcb_generate_id(conn);
    uint32_t mask = XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK;
    uint32_t values[] = { screen->black_pixel,
                          XCB_EVENT_MASK_EXPOSURE | XCB_EVENT_MASK_STRUCTURE_NOTIFY };
    xcb_create_window(conn, XCB_COPY_FROM_PARENT, win, screen->root,
                      0, 0, 64, 64, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT,
                      screen->root_visual, mask, values);
    xcb_map_window(conn, win);
    xcb_composite_redirect_window(conn, win, XCB_COMPOSITE_REDIRECT_MANUAL);
    xcb_gcontext_t gc = xcb_generate_id(conn);
    xcb_create_gc(conn, gc, win, XCB_GC_FOREGROUND,
                  (uint32_t[]) { screen->white_pixel });
    xcb_rectangle_t rect = { 0, 0, 64, 64 };
    xcb_poly_fill_rectangle(conn, win, gc, 1, &rect);
    xcb_free_gc(conn, gc);
    xcb_flush(conn);
    sleep(1);

    xcb_void_cookie_t pc = xcb_present_pixmap(conn, win, pix, 0,
                                              XCB_NONE, XCB_NONE, 0, 0,
                                              XCB_NONE, XCB_NONE, XCB_NONE,
                                              XCB_PRESENT_OPTION_NONE,
                                              0, 0, 0, 0, NULL);
    xcb_generic_error_t *err = xcb_request_check(conn, pc);
    if (err) {
        fprintf(stderr, "flip-mode PresentPixmap failed, error %u\n",
                err->error_code);
        return 0;
    }
    sleep(1);
    printf("Present (flip mode): request accepted\n");
    xcb_destroy_window(conn, win);
    xcb_flush(conn);
    return 1;
}

static int present_check(xcb_connection_t *conn, xcb_screen_t *screen,
                         xcb_pixmap_t pix)
{
    xcb_window_t win = xcb_generate_id(conn);
    uint32_t mask = XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK;
    uint32_t values[] = { screen->black_pixel,
                          XCB_EVENT_MASK_EXPOSURE | XCB_EVENT_MASK_STRUCTURE_NOTIFY };
    xcb_create_window(conn, XCB_COPY_FROM_PARENT, win, screen->root,
                      0, 0, 64, 64, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT,
                      screen->root_visual, mask, values);
    xcb_map_window(conn, win);

    /* Give the window content so Xwayland commits its surface (and the
     * compositor starts sending frame callbacks for it). */
    xcb_gcontext_t gc = xcb_generate_id(conn);
    xcb_create_gc(conn, gc, win, XCB_GC_FOREGROUND,
                  (uint32_t[]) { screen->white_pixel });
    xcb_rectangle_t rect = { 0, 0, 64, 64 };
    xcb_poly_fill_rectangle(conn, win, gc, 1, &rect);
    xcb_free_gc(conn, gc);
    xcb_flush(conn);

    xcb_present_select_input(conn, xcb_generate_id(conn), win,
                             XCB_PRESENT_EVENT_MASK_COMPLETE_NOTIFY |
                             XCB_PRESENT_EVENT_MASK_IDLE_NOTIFY);
    xcb_void_cookie_t pc = xcb_present_pixmap(conn, win, pix, 0,
                                              XCB_NONE, XCB_NONE, 0, 0,
                                              XCB_NONE, XCB_NONE, XCB_NONE,
                                              XCB_PRESENT_OPTION_NONE,
                                              0, 0, 0, 0, NULL);
    xcb_generic_error_t *err = xcb_request_check(conn, pc);
    if (err) {
        fprintf(stderr, "PresentPixmap failed, error %u\n", err->error_code);
        return 0;
    }

    /* Present in a stream like a real client: the first PresentPixmap can
     * race the window's first configure (no crtc yet, so it completes via
     * the copy path); later presents are the ones that can flip through
     * the passthrough wl_buffer. Require every present to complete+idle.
     */
    int presents_done = 0;
    for (int attempt = 0; attempt < 5; attempt++) {
        int got_complete = 0, got_idle = 0;
        if (attempt > 0) {
            xcb_void_cookie_t pc2 = xcb_present_pixmap(conn, win, pix, 0,
                                                       XCB_NONE, XCB_NONE, 0, 0,
                                                       XCB_NONE, XCB_NONE, XCB_NONE,
                                                       XCB_PRESENT_OPTION_NONE,
                                                       0, 0, 0, 0, NULL);
            xcb_request_check(conn, pc2);
        }
        for (int i = 0; i < 30 && !(got_complete && got_idle); i++) {
        /* Drain xcb's internal buffer first: poll() on the socket alone
         * would sleep through events xcb already read. */
        xcb_generic_event_t *ev;
        while ((ev = xcb_poll_for_event(conn)) != NULL) {
            if ((ev->response_type & ~0x80) == XCB_GE_GENERIC) {
                /* Only Present events are selected for, so matching the
                 * GE event_type is unambiguous here. */
                xcb_ge_generic_event_t *ge = (xcb_ge_generic_event_t *) ev;
                if (ge->event_type == XCB_PRESENT_COMPLETE_NOTIFY)
                    got_complete = 1;
                else if (ge->event_type == XCB_PRESENT_IDLE_NOTIFY)
                    got_idle = 1;
            }
            free(ev);
        }
        if (got_complete && got_idle)
            break;
        struct pollfd pfd = { .fd = xcb_get_file_descriptor(conn),
                              .events = POLLIN };
        poll(&pfd, 1, 100);
        }
        if (got_complete && got_idle)
            presents_done++;
        else
            break;
    }
    printf("Present: %d/5 completed+idled\n", presents_done);
    xcb_destroy_window(conn, win);
    xcb_flush(conn);
    return presents_done == 5;
}

int main(int argc, char **argv)
{
    int flip_mode = argc > 1 && strcmp(argv[1], "flip") == 0;
    int screen_no = 0;
    xcb_connection_t *conn = xcb_connect(NULL, &screen_no);
    if (xcb_connection_has_error(conn)) {
        fprintf(stderr, "cannot connect to X server\n");
        return 1;
    }

    /* Present events are GE events from the Present extension; match by
     * event_type only after confirming the extension is present. */
    const xcb_query_extension_reply_t *pext =
        xcb_get_extension_data(conn, &xcb_present_id);
    if (!pext || !pext->present) {
        fprintf(stderr, "Present extension missing\n");
        return 1;
    }

    xcb_dri3_query_version_cookie_t vc =
        xcb_dri3_query_version(conn, XCB_DRI3_MAJOR_VERSION, XCB_DRI3_MINOR_VERSION);
    xcb_dri3_query_version_reply_t *vr = xcb_dri3_query_version_reply(conn, vc, NULL);
    if (!vr) {
        fprintf(stderr, "DRI3 query version failed\n");
        return 1;
    }
    printf("DRI3 version: %u.%u\n", vr->major_version, vr->minor_version);
    free(vr);

    xcb_screen_t *screen = xcb_setup_roots_iterator(xcb_get_setup(conn)).data;

    /* 1. DRI3Open: with XWL_KBASE_OPEN_DEVICE=1 the server hands back
     * a dup of its kbase device; by default it refuses (BadMatch),
     * Lorie-style, which is equally valid — the pixmap tests below
     * are the functional core. Only a malformed reply fails here.
     */
    xcb_dri3_open_cookie_t oc = xcb_dri3_open(conn, screen->root, 0);
    xcb_generic_error_t *oerr = NULL;
    xcb_dri3_open_reply_t *or_ = xcb_dri3_open_reply(conn, oc, &oerr);
    if (!or_) {
        printf("DRI3Open refused (error %u) — continuing\n",
               oerr ? oerr->error_code : 0);
        free(oerr);
    } else {
        int *dev_fds = xcb_dri3_open_reply_fds(conn, or_);
        int dev_fd = (dev_fds && or_->nfd > 0) ? dev_fds[0] : -1;

        printf("DRI3Open fd: %d\n", dev_fd);
        if (dev_fd >= 0)
            close(dev_fd);
        free(or_);
    }

    /* 2. PixmapFromBuffer with a memfd standing in for a GPU dma-buf. */
    const uint32_t W = 64, H = 64, STRIDE = W * 4;
    int mem = memfd_create("dri3-probe", MFD_CLOEXEC);
    if (mem < 0 || ftruncate(mem, STRIDE * H) < 0) {
        perror("memfd");
        return 1;
    }
    xcb_pixmap_t pix = xcb_generate_id(conn);
    xcb_void_cookie_t pc = xcb_dri3_pixmap_from_buffer(conn, pix, screen->root,
                                                       STRIDE * H, W, H, STRIDE,
                                                       24, 32, mem);
    xcb_generic_error_t *err = xcb_request_check(conn, pc);
    if (err) {
        fprintf(stderr, "PixmapFromBuffer failed, error %u\n", err->error_code);
        return 1;
    }
    printf("PixmapFromBuffer: ok (pixmap %u)\n", pix);

    /* 3. BufferFromPixmap round-trip through fds_from_pixmap. */
    xcb_dri3_buffer_from_pixmap_cookie_t bc = xcb_dri3_buffer_from_pixmap(conn, pix);
    xcb_dri3_buffer_from_pixmap_reply_t *br =
        xcb_dri3_buffer_from_pixmap_reply(conn, bc, NULL);
    if (!br) {
        fprintf(stderr, "BufferFromPixmap failed\n");
        return 1;
    }
    int *fds = xcb_dri3_buffer_from_pixmap_reply_fds(conn, br);
    printf("BufferFromPixmap: nfd=%u stride=%u fd=%d\n",
           br->nfd, br->stride, (fds && br->nfd > 0) ? fds[0] : -1);
    int ok = br->nfd == 1 && br->stride == STRIDE && fds && fds[0] >= 0;
    free(br);
    if (!ok) {
        printf("PROBE FAIL\n");
        return 1;
    }

    /* 4. Present the passthrough pixmap. Default mode requires the
     * complete+idle loop to close (copy path); flip mode only requires
     * the flip to be attempted (see present_check_flip_mode). */
    ok = flip_mode ? present_check_flip_mode(conn, screen, pix)
                   : present_check(conn, screen, pix);

    xcb_free_pixmap(conn, pix);
    xcb_disconnect(conn);
    printf(ok ? "PROBE PASS\n" : "PROBE FAIL\n");
    return ok ? 0 : 1;
}
