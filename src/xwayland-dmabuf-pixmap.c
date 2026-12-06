/*
 * Copyright © 2026 eMoonT
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 */

/*
 * DRI3 dma-buf passthrough backend for Xwayland.
 *
 * On devices whose GPU is only exposed through a vendor kernel interface
 * (e.g. /dev/mali0 via mali_kbase on MediaTek Dimensity) there is no DRM
 * render node, so the stock glamor/GBM DRI3 provider in
 * xwayland-glamor-gbm.c can never initialize and Xwayland advertises no
 * usable DRI3 at all.
 *
 * This backend is the server half of the arrangement that the kbase Mesa
 * forks (PANVK_KBASE_DRI3=raw) already implement on the client half, and
 * that Termux:X11's Lorie DDX proved on the server half: pixmaps wrap the
 * client's dma-buf fd directly, no GBM import, no GPU copy in the server.
 * Presentation (wrapping the dma-buf as a wl_buffer for the compositor)
 * hooks into the window-buffer path in a later milestone; this file owns
 * the DRI3 provider registration and the pixmap bookkeeping.
 *
 * Modeled on Lorie's dri3_screen_info (termux-x11, InitOutput.c):
 * version 2, minimal formats/modifiers, no syncobj (DRI3 1.2 xshmfence
 * fences are handled by the core). Unlike Lorie we do provide open_client,
 * handing the client a dup of the kbase device node: raw-mode clients
 * ignore its semantics, but it lets more loaders proceed to the pixmap
 * stage instead of dying on DRI3Open.
 */

#include <xwayland-config.h>

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <drm_fourcc.h>

#include "misc.h"
#include "os.h"
#include "pixmapstr.h"
#include "privates.h"
#include "scrnintstr.h"

#include <dri3.h>

#include "xwayland-dmabuf-pixmap.h"

static DevPrivateKeyRec xwl_dmabuf_pixmap_private_key;

static DestroyPixmapProcPtr xwl_dmabuf_saved_destroy_pixmap;

static const char *
xwl_dmabuf_device_path(void)
{
    const char *path = getenv("XWL_KBASE_DEVICE");

    return path ? path : "/dev/mali0";
}

struct xwl_dmabuf_pixmap *
xwl_dmabuf_pixmap_get(PixmapPtr pixmap)
{
    return dixLookupPrivate(&pixmap->devPrivates,
                            &xwl_dmabuf_pixmap_private_key);
}

static int
xwl_dmabuf_open_client(ClientPtr client, ScreenPtr screen,
                       RRProviderPtr provider, int *pfd)
{
    int fd = open(xwl_dmabuf_device_path(), O_RDWR | O_CLOEXEC);

    (void) client;
    (void) screen;
    (void) provider;

    if (fd < 0)
        return BadAlloc;

    *pfd = fd;
    return Success;
}

static PixmapPtr
xwl_dmabuf_pixmap_from_fds(ScreenPtr screen, CARD8 num_fds, const int *fds,
                           CARD16 width, CARD16 height,
                           const CARD32 *strides, const CARD32 *offsets,
                           CARD8 depth, CARD8 bpp, CARD64 modifier)
{
    struct xwl_dmabuf_pixmap *priv;
    PixmapPtr pixmap;
    int fd;

    /* Single-plane only; that is all the kbase WSI ever exports. */
    if (num_fds != 1 || fds[0] < 0)
        return NULL;
    if (!width || !height || bpp != 32 || (depth != 24 && depth != 32))
        return NULL;
    if (modifier != DRM_FORMAT_MOD_INVALID &&
        modifier != DRM_FORMAT_MOD_LINEAR)
        return NULL;
    if (strides[0] < (CARD32) width * 4)
        return NULL;

    /* The dri3 core closes the transport fds as soon as this hook
     * returns (see proc_dri3_pixmap_from_buffer(s) in dri3_request.c),
     * so the fd must be duplicated here to outlive the request.
     */
    fd = fcntl(fds[0], F_DUPFD_CLOEXEC, 0);
    if (fd < 0)
        return NULL;

    pixmap = screen->CreatePixmap(screen, width, height, depth, 0);
    if (!pixmap) {
        close(fd);
        return NULL;
    }

    priv = malloc(sizeof(*priv));
    if (!priv) {
        screen->DestroyPixmap(pixmap);
        close(fd);
        return NULL;
    }

    priv->fd = fd;
    priv->stride = strides[0];
    priv->offset = offsets[0];
    priv->modifier = modifier;
    dixSetPrivate(&pixmap->devPrivates,
                  &xwl_dmabuf_pixmap_private_key, priv);

    return pixmap;
}

static int
xwl_dmabuf_fds_from_pixmap(ScreenPtr screen, PixmapPtr pixmap,
                           int *fds, uint32_t *strides, uint32_t *offsets,
                           uint64_t *modifier)
{
    struct xwl_dmabuf_pixmap *priv = xwl_dmabuf_pixmap_get(pixmap);

    (void) screen;

    if (!priv)
        return 0;

    fds[0] = fcntl(priv->fd, F_DUPFD_CLOEXEC, 0);
    if (fds[0] < 0)
        return 0;

    strides[0] = priv->stride;
    offsets[0] = priv->offset;
    *modifier = priv->modifier;
    return 1;
}

static int
xwl_dmabuf_get_formats(ScreenPtr screen, CARD32 *num_formats,
                       CARD32 **formats)
{
    static CARD32 supported_formats[] = {
        DRM_FORMAT_XRGB8888,
        DRM_FORMAT_ARGB8888,
    };

    (void) screen;

    *num_formats = ARRAY_SIZE(supported_formats);
    *formats = supported_formats;
    return TRUE;
}

static int
xwl_dmabuf_get_modifiers(ScreenPtr screen, uint32_t format,
                         uint32_t *num_modifiers, uint64_t **modifiers)
{
    static uint64_t supported_modifiers[] = {
        DRM_FORMAT_MOD_INVALID,
        DRM_FORMAT_MOD_LINEAR,
    };

    (void) screen;

    if (format != DRM_FORMAT_XRGB8888 && format != DRM_FORMAT_ARGB8888) {
        *num_modifiers = 0;
        *modifiers = NULL;
        return TRUE;
    }

    *num_modifiers = ARRAY_SIZE(supported_modifiers);
    *modifiers = supported_modifiers;
    return TRUE;
}

static int
xwl_dmabuf_get_drawable_modifiers(DrawablePtr draw, uint32_t format,
                                  uint32_t *num_modifiers,
                                  uint64_t **modifiers)
{
    (void) draw;
    (void) format;

    *num_modifiers = 0;
    *modifiers = NULL;
    return FALSE;
}

static Bool
xwl_dmabuf_destroy_pixmap(PixmapPtr pixmap)
{
    struct xwl_dmabuf_pixmap *priv = xwl_dmabuf_pixmap_get(pixmap);
    ScreenPtr screen = pixmap->drawable.pScreen;
    Bool ret;

    if (priv) {
        dixSetPrivate(&pixmap->devPrivates,
                      &xwl_dmabuf_pixmap_private_key, NULL);
        close(priv->fd);
        free(priv);
    }

    screen->DestroyPixmap = xwl_dmabuf_saved_destroy_pixmap;
    ret = screen->DestroyPixmap(pixmap);
    screen->DestroyPixmap = xwl_dmabuf_destroy_pixmap;
    return ret;
}

static dri3_screen_info_rec xwl_dmabuf_dri3_info = {
    .version = 2,
    .open_client = xwl_dmabuf_open_client,
    .pixmap_from_fds = xwl_dmabuf_pixmap_from_fds,
    .fds_from_pixmap = xwl_dmabuf_fds_from_pixmap,
    .get_formats = xwl_dmabuf_get_formats,
    .get_modifiers = xwl_dmabuf_get_modifiers,
    .get_drawable_modifiers = xwl_dmabuf_get_drawable_modifiers,
};

Bool
xwl_dmabuf_passthrough_init(ScreenPtr screen)
{
    if (!getenv("XWL_DMABUF_PASSTHROUGH"))
        return TRUE;

    if (!dixRegisterPrivateKey(&xwl_dmabuf_pixmap_private_key,
                               PRIVATE_PIXMAP, 0))
        return FALSE;

    xwl_dmabuf_saved_destroy_pixmap = screen->DestroyPixmap;
    screen->DestroyPixmap = xwl_dmabuf_destroy_pixmap;

    if (!dri3_screen_init(screen, &xwl_dmabuf_dri3_info)) {
        screen->DestroyPixmap = xwl_dmabuf_saved_destroy_pixmap;
        ErrorF("xwayland-kbase: failed to register DRI3 passthrough\n");
        return FALSE;
    }

    ErrorF("xwayland-kbase: DRI3 dma-buf passthrough enabled (device %s)\n",
           xwl_dmabuf_device_path());
    return TRUE;
}
