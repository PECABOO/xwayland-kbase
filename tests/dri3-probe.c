/* Minimal DRI3 passthrough probe: open, pixmap-from-buffer, buffer-from-pixmap.
 * Exit 0 only if all three steps succeed against the X server on $DISPLAY.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <xcb/xcb.h>
#include <xcb/dri3.h>

int main(void)
{
    int screen_no = 0;
    xcb_connection_t *conn = xcb_connect(NULL, &screen_no);
    if (xcb_connection_has_error(conn)) {
        fprintf(stderr, "cannot connect to X server\n");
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

    /* 1. DRI3Open: server should hand back a dup of its kbase device. */
    xcb_dri3_open_cookie_t oc = xcb_dri3_open(conn, screen->root, 0);
    xcb_dri3_open_reply_t *or_ = xcb_dri3_open_reply(conn, oc, NULL);
    if (!or_) {
        fprintf(stderr, "DRI3Open failed\n");
        return 1;
    }
    int *dev_fds = xcb_dri3_open_reply_fds(conn, or_);
    int dev_fd = (dev_fds && or_->nfd > 0) ? dev_fds[0] : -1;
    printf("DRI3Open fd: %d\n", dev_fd);
    if (dev_fd < 0)
        return 1;
    free(or_);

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

    xcb_free_pixmap(conn, pix);
    xcb_disconnect(conn);
    printf(ok ? "PROBE PASS\n" : "PROBE FAIL\n");
    return ok ? 0 : 1;
}
