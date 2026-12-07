/*
 * blit-bench.c — is a GPU dma-buf blit actually faster than the CPU memcpy
 * that present_copy_region does today?
 *
 * The copy path in xwayland-kbase reads a CPU mmap of the client's dma-buf
 * and lets the X server memcpy it (present_copy_region -> fb CopyArea). The
 * question this tool answers before touching the server: can we instead do
 * the copy on the GPU (EGL surfaceless + Zink, two dma-buf EGLImages and
 * glBlitFramebuffer), and is it faster than memcpy at realistic sizes?
 *
 * It measures, for several sizes:
 *   - CPU memcpy of one frame (read src map -> write dst map)
 *   - GPU glBlitFramebuffer from src dma-buf to dst dma-buf
 * both with the buffers still in dma-buf (mmap only for the memcpy case;
 * the blit path never touches CPU memory).
 *
 * Build (on the device, inside the container):
 *   gcc -O2 -o blit-bench blit-bench.c \
 *       $(pkg-config --cflags --libs egl glesv2 libdrm)
 *
 * Run (must be in the same env the compositor uses):
 *   MESA_LOADER_DRIVER_OVERRIDE=zink GALLIUM_DRIVER=zink \
 *   PANVK_KBASE_DEVICE=/dev/mali0 PANVK_KBASE_WSI_NATIVE=1 \
 *   VK_DRIVER_FILES=/usr/share/vulkan/icd.d/panfrost_kbase_icd.aarch64.json \
 *   ./blit-bench
 *
 * Exit codes: 0 ran, 1 EGL/setup failed (read the prints — they say which step).
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>

#include <linux/dma-heap.h>
#include <drm_fourcc.h>

/* ------------------------------------------------------------------ */
/* timing                                                             */
/* ------------------------------------------------------------------ */
static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

/* ------------------------------------------------------------------ */
/* dma-buf from the system heap                                       */
/* ------------------------------------------------------------------ */
static int dmabuf_alloc(size_t size, int *fd_out, size_t *stride_out,
                        uint32_t width)
{
    int heap = open("/dev/dma_heap/system", O_RDWR | O_CLOEXEC);
    if (heap < 0) {
        fprintf(stderr, "open /dev/dma_heap/system: %s\n", strerror(errno));
        return -1;
    }
    /* ARGB8888, align stride up to 64 */
    size_t stride = ((size_t)width * 4 + 63) & ~(size_t)63;
    size_t height = size / ((size_t)width * 4);
    size_t len = stride * height;
    if (len < size) len = size;

    struct dma_heap_allocation_data data = {
        .len = len,
        .fd_flags = O_RDWR | O_CLOEXEC,
    };
    if (ioctl(heap, DMA_HEAP_IOCTL_ALLOC, &data) < 0) {
        fprintf(stderr, "DMA_HEAP_IOCTL_ALLOC(%zu): %s\n", len, strerror(errno));
        close(heap);
        return -1;
    }
    close(heap);
    *fd_out = (int)data.fd;
    *stride_out = stride;
    return 0;
}

/* ------------------------------------------------------------------ */
/* EGL                                                                */
/* ------------------------------------------------------------------ */
static PFNEGLGETPLATFORMDISPLAYEXTPROC p_eglGetPlatformDisplayEXT;
static PFNEGLCREATEIMAGEKHRPROC p_eglCreateImageKHR;
static PFNEGLDESTROYIMAGEKHRPROC p_eglDestroyImageKHR;
static PFNGLEGLIMAGETARGETTEXTURE2DOESPROC p_glEGLImageTargetTexture2DOES;
static PFNGLEGLIMAGETARGETRENDERBUFFERSTORAGEOESPROC p_glEGLImageTargetRenderbufferStorageOES;

static EGLDisplay g_dpy;
static EGLContext g_ctx;
static EGLConfig  g_cfg;

static int egl_setup(void)
{
    p_eglGetPlatformDisplayEXT =
        (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    p_eglCreateImageKHR =
        (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
    p_eglDestroyImageKHR =
        (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
    p_glEGLImageTargetTexture2DOES =
        (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
    p_glEGLImageTargetRenderbufferStorageOES =
        (PFNGLEGLIMAGETARGETRENDERBUFFERSTORAGEOESPROC)eglGetProcAddress("glEGLImageTargetRenderbufferStorageOES");
    if (!p_eglGetPlatformDisplayEXT || !p_eglCreateImageKHR ||
        !p_glEGLImageTargetTexture2DOES || !p_glEGLImageTargetRenderbufferStorageOES) {
        fprintf(stderr, "missing EGL/GLES extension entry points\n");
        return -1;
    }

    /* surfaceless: exactly how the anland compositor brings up EGL on kbase */
    g_dpy = p_eglGetPlatformDisplayEXT(EGL_PLATFORM_SURFACELESS_MESA,
                                       EGL_DEFAULT_DISPLAY, NULL);
    if (g_dpy == EGL_NO_DISPLAY) {
        fprintf(stderr, "eglGetPlatformDisplay(SURFACELESS) failed 0x%x\n",
                eglGetError());
        return -1;
    }
    EGLint major, minor;
    if (!eglInitialize(g_dpy, &major, &minor)) {
        fprintf(stderr, "eglInitialize failed 0x%x\n", eglGetError());
        return -1;
    }
    printf("EGL %d.%d  vendor=%s\n", major, minor, eglQueryString(g_dpy, EGL_VENDOR));
    printf("  extensions have dma_buf_import: %s\n",
           strstr(eglQueryString(g_dpy, EGL_EXTENSIONS),
                  "EGL_EXT_image_dma_buf_import") ? "yes" : "NO");
    printf("  GL_RENDERER will be printed after context creation\n");

    EGLint cfg_attrs[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
        EGL_NONE
    };
    EGLint n = 0;
    if (!eglChooseConfig(g_dpy, cfg_attrs, &g_cfg, 1, &n) || n < 1) {
        fprintf(stderr, "eglChooseConfig failed (n=%d) 0x%x\n", n, eglGetError());
        return -1;
    }
    eglBindAPI(EGL_OPENGL_ES_API);
    EGLint ctx_attrs[] = { EGL_CONTEXT_MAJOR_VERSION, 3,
                           EGL_CONTEXT_MINOR_VERSION, 0, EGL_NONE };
    g_ctx = eglCreateContext(g_dpy, g_cfg, EGL_NO_CONTEXT, ctx_attrs);
    if (g_ctx == EGL_NO_CONTEXT) {
        fprintf(stderr, "eglCreateContext failed 0x%x\n", eglGetError());
        return -1;
    }
    if (!eglMakeCurrent(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, g_ctx)) {
        fprintf(stderr, "eglMakeCurrent failed 0x%x\n", eglGetError());
        return -1;
    }
    printf("  GL_RENDERER: %s\n", glGetString(GL_RENDERER));
    printf("  GL_VERSION : %s\n", glGetString(GL_VERSION));
    return 0;
}

/* ------------------------------------------------------------------ */
/* import a dma-buf as an EGLImage                                    */
/* ------------------------------------------------------------------ */
static EGLImageKHR import_dmabuf(int fd, int width, int height, int stride)
{
    EGLint attrs[] = {
        EGL_WIDTH, width,
        EGL_HEIGHT, height,
        EGL_LINUX_DRM_FOURCC_EXT, DRM_FORMAT_ARGB8888,
        EGL_DMA_BUF_PLANE0_FD_EXT, fd,
        EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0,
        EGL_DMA_BUF_PLANE0_PITCH_EXT, stride,
        EGL_NONE
    };
    EGLImageKHR img = p_eglCreateImageKHR(g_dpy, EGL_NO_CONTEXT,
                                          EGL_LINUX_DMA_BUF_EXT, NULL, attrs);
    if (img == EGL_NO_IMAGE_KHR)
        fprintf(stderr, "eglCreateImageKHR(dma_buf) failed 0x%x "
                "(EGL_EXT_image_dma_buf_import needs to work)\n", eglGetError());
    return img;
}

/* ------------------------------------------------------------------ */
/* one benchmark size                                                 */
/* ------------------------------------------------------------------ */
static void bench(int width, int height, int iters)
{
    size_t bytes = (size_t)width * height * 4;
    int src_fd = -1, dst_fd = -1;
    size_t src_stride = 0, dst_stride = 0;

    if (dmabuf_alloc(bytes, &src_fd, &src_stride, width) < 0) return;
    if (dmabuf_alloc(bytes, &dst_fd, &dst_stride, width) < 0) { close(src_fd); return; }

    EGLImageKHR src_img = import_dmabuf(src_fd, width, height, (int)src_stride);
    EGLImageKHR dst_img = import_dmabuf(dst_fd, width, height, (int)dst_stride);
    if (src_img == EGL_NO_IMAGE_KHR || dst_img == EGL_NO_IMAGE_KHR) {
        if (src_img != EGL_NO_IMAGE_KHR) p_eglDestroyImageKHR(g_dpy, src_img);
        if (dst_img != EGL_NO_IMAGE_KHR) p_eglDestroyImageKHR(g_dpy, dst_img);
        close(src_fd); close(dst_fd);
        return;
    }

    /* --- GPU blit setup: src as texture in read FBO, dst as renderbuffer
     *     in draw FBO, then glBlitFramebuffer between them --- */
    GLuint tex = 0, rb = 0, fbo_read = 0, fbo_draw = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    p_glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, src_img);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

    glGenFramebuffers(1, &fbo_read);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo_read);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                           GL_TEXTURE_2D, tex, 0);

    glGenRenderbuffers(1, &rb);
    glBindRenderbuffer(GL_RENDERBUFFER, rb);
    p_glEGLImageTargetRenderbufferStorageOES(GL_RENDERBUFFER, dst_img);
    glGenFramebuffers(1, &fbo_draw);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo_draw);
    glFramebufferRenderbuffer(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                              GL_RENDERBUFFER, rb);

    GLenum rstat = glCheckFramebufferStatus(GL_READ_FRAMEBUFFER);
    GLenum dstat = glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER);
    if (rstat != GL_FRAMEBUFFER_COMPLETE || dstat != GL_FRAMEBUFFER_COMPLETE) {
        fprintf(stderr, "%dx%d: FBO incomplete read=0x%x draw=0x%x\n",
                width, height, rstat, dstat);
        goto cleanup;
    }

    /* --- CPU memcpy baseline (mmap both, copy) --- */
    void *smap = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, src_fd, 0);
    void *dmap = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, dst_fd, 0);
    double memcpy_ms = -1;
    if (smap != MAP_FAILED && dmap != MAP_FAILED) {
        memset(smap, 0x42, bytes);
        double t0 = now_ms();
        for (int i = 0; i < iters; i++)
            memcpy(dmap, smap, bytes);
        memcpy_ms = (now_ms() - t0) / iters;
    }

    /* --- GPU blit timing --- */
    glFinish();
    double t0 = now_ms();
    for (int i = 0; i < iters; i++) {
        glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo_read);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo_draw);
        glBlitFramebuffer(0, 0, width, height, 0, 0, width, height,
                          GL_COLOR_BUFFER_BIT, GL_NEAREST);
    }
    glFinish();
    double blit_ms = (now_ms() - t0) / iters;

    double mb = bytes / (1024.0 * 1024.0);
    printf("%4dx%-4d  %6.2f MB  memcpy %7.3f ms (%6.1f GB/s)   "
           "blit %7.3f ms (%6.1f GB/s)   %s\n",
           width, height, mb, memcpy_ms,
           memcpy_ms > 0 ? (mb / 1024.0) / (memcpy_ms / 1000.0) : 0,
           blit_ms, (mb / 1024.0) / (blit_ms / 1000.0),
           (memcpy_ms > 0 && blit_ms < memcpy_ms) ? "BLIT faster" :
           (memcpy_ms > 0 ? "memcpy faster" : "blit only"));

    if (smap != MAP_FAILED) munmap(smap, bytes);
    if (dmap != MAP_FAILED) munmap(dmap, bytes);

cleanup:
    glDeleteFramebuffers(1, &fbo_read);
    glDeleteFramebuffers(1, &fbo_draw);
    glDeleteRenderbuffers(1, &rb);
    glDeleteTextures(1, &tex);
    p_eglDestroyImageKHR(g_dpy, src_img);
    p_eglDestroyImageKHR(g_dpy, dst_img);
    close(src_fd);
    close(dst_fd);
}

int main(void)
{
    if (egl_setup() != 0)
        return 1;

    printf("\n  size            bytes      CPU memcpy               GPU blit            winner\n");
    printf("  ----------------------------------------------------------------------------------\n");
    bench(800, 600, 200);
    bench(1280, 720, 200);
    bench(1920, 1080, 100);
    bench(2560, 1440, 60);
    bench(3000, 2120, 60);

    eglMakeCurrent(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroyContext(g_dpy, g_ctx);
    eglTerminate(g_dpy);
    return 0;
}
