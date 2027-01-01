/*
 * QEMU SDL display driver -- opengl support
 *
 * Copyright (c) 2014 Red Hat
 *
 * Authors:
 *     Gerd Hoffmann <kraxel@redhat.com>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#include "qemu/osdep.h"
#include "qemu/main-loop.h"
#include "qemu/error-report.h"
#include "ui/console.h"
#include "ui/input.h"
#include "ui/sdl2.h"

#ifdef WIN32
/*
 * fvm3dx: SwapBuffers() waits for the monitor's blank here (sdl2_window_create()), up to a whole refresh once a picture queues up in the driver.
 * On the main loop that would hold the big lock: the guest's sound card would stand still and its processor with it. So a thread of its own
 * swaps; it has the window's context for that long, and the main loop takes the context back before it draws again.
 */
typedef struct Sdl2Swapper {
    QemuThread thread;
    QemuMutex mutex;
    QemuCond wanted;
    QemuCond done;
    bool busy;
    HDC device_context;
    HGLRC gl_context;
    QEMUBH *done_bh;
} Sdl2Swapper;

/* How long the main loop waits at a time before it looks after messages other threads sent to its windows; SwapBuffers() may send some. */
#define SDL2_SWAPPER_WAIT_MILLISECONDS 1

static void *sdl2_swapper_main(void *opaque)
{
    Sdl2Swapper *swapper = opaque;

    qemu_mutex_lock(&swapper->mutex);
    for (;;) {
        while (!swapper->busy) {
            qemu_cond_wait(&swapper->wanted, &swapper->mutex);
        }
        qemu_mutex_unlock(&swapper->mutex);
        wglMakeCurrent(swapper->device_context, swapper->gl_context);
        SwapBuffers(swapper->device_context);
        wglMakeCurrent(NULL, NULL);
        qemu_mutex_lock(&swapper->mutex);
        swapper->busy = false;
        qemu_cond_signal(&swapper->done);
        qemu_bh_schedule(swapper->done_bh);
    }
    return NULL;
}

static bool sdl2_gl_swapping(struct sdl2_console *scon)
{
    if (scon->swapper == NULL) {
        return false;
    }
    qemu_mutex_lock(&scon->swapper->mutex);
    bool busy = scon->swapper->busy;
    qemu_mutex_unlock(&scon->swapper->mutex);
    return busy;
}

/* Main loop: shows the picture that came while the thread was waiting. */
static void sdl2_gl_swap_done(void *opaque)
{
    struct sdl2_console *scon = opaque;

    if (!scon->real_window || sdl2_gl_swapping(scon)) {
        return;
    }
    QemuDmaBuf *dmabuf = scon->late_dmabuf;
    bool flush = scon->late_flush;
    scon->late_dmabuf = NULL;
    scon->late_flush = false;
    if (dmabuf) {
        sdl2_gl_scanout_dmabuf(&scon->dcl, dmabuf);
    }
    if (flush) {
        sdl2_gl_scanout_flush(&scon->dcl, 0, 0, 0, 0);
    }
}

void sdl2_gl_acquire(struct sdl2_console *scon)
{
    Sdl2Swapper *swapper = scon->swapper;

    if (swapper) {
        qemu_mutex_lock(&swapper->mutex);
        while (swapper->busy) {
            bool done = qemu_cond_timedwait(&swapper->done, &swapper->mutex, SDL2_SWAPPER_WAIT_MILLISECONDS);
            if (!done) {
                MSG message;
                qemu_mutex_unlock(&swapper->mutex);
                PeekMessageW(&message, NULL, 0, 0, PM_NOREMOVE);
                qemu_mutex_lock(&swapper->mutex);
            }
        }
        qemu_mutex_unlock(&swapper->mutex);
    }
    SDL_GL_MakeCurrent(scon->real_window, scon->winctx);
}

/* The window's context is current, and is not afterwards. */
static void sdl2_gl_swap(struct sdl2_console *scon)
{
    Sdl2Swapper *swapper = scon->swapper;

    if (swapper == NULL) {
        swapper = g_new0(Sdl2Swapper, 1);
        qemu_mutex_init(&swapper->mutex);
        qemu_cond_init(&swapper->wanted);
        qemu_cond_init(&swapper->done);
        swapper->done_bh = qemu_bh_new(sdl2_gl_swap_done, scon);
        scon->swapper = swapper;
        qemu_thread_create(&swapper->thread, "sdl2-swap", sdl2_swapper_main, swapper, QEMU_THREAD_DETACHED);
    }
    HDC device_context = wglGetCurrentDC();
    HGLRC gl_context = wglGetCurrentContext();
    SDL_GL_MakeCurrent(scon->real_window, NULL);
    qemu_mutex_lock(&swapper->mutex);
    swapper->device_context = device_context;
    swapper->gl_context = gl_context;
    swapper->busy = true;
    qemu_cond_signal(&swapper->wanted);
    qemu_mutex_unlock(&swapper->mutex);
}
#else
void sdl2_gl_acquire(struct sdl2_console *scon)
{
    SDL_GL_MakeCurrent(scon->real_window, scon->winctx);
}

static void sdl2_gl_swap(struct sdl2_console *scon)
{
    SDL_GL_SwapWindow(scon->real_window);
}
#endif

static void sdl2_set_scanout_mode(struct sdl2_console *scon, bool scanout)
{
    if (scon->scanout_mode == scanout) {
        return;
    }

    scon->scanout_mode = scanout;
    if (!scon->scanout_mode) {
        egl_fb_destroy(&scon->guest_fb);
        if (scon->surface) {
            surface_gl_destroy_texture(scon->gls, scon->surface);
            surface_gl_create_texture(scon->gls, scon->surface);
        }
    }
}

static void sdl2_gl_render_surface(struct sdl2_console *scon)
{
    int ww, wh;

    sdl2_gl_acquire(scon);

    SDL_GetWindowSize(scon->real_window, &ww, &wh);
    /* fvm3dx: the rectangle the pointer goes through as well; GL counts its rows from the bottom. */
    SDL_Rect picture;
    sdl2_picture_rectangle(scon, ww, wh, &picture);
    int picture_bottom = wh - picture.y - picture.h;
    glViewport(picture.x, picture_bottom, picture.w, picture.h);

    QemuConsoleScaling scaling = qemu_console_get_scaling(scon->dcl.con);
    if (scaling == QEMU_CONSOLE_SCALING_UNSET) {
        surface_gl_render_texture(scon->gls, scon->surface);
    } else {
        /* fvm3dx: black bars like the scanout's, where surface_gl_render_texture() clears dark grey. */
        const GLfloat black = 0.0f;
        const bool flipped = false;
        glClearColor(black, black, black, black);
        glClear(GL_COLOR_BUFFER_BIT);
        qemu_gl_run_texture_blit(scon->gls, flipped);
    }
    sdl2_view_draw(scon, ww, wh);
    sdl2_gl_swap(scon);
}

void sdl2_gl_update(DisplayChangeListener *dcl,
                    int x, int y, int w, int h)
{
    struct sdl2_console *scon = container_of(dcl, struct sdl2_console, dcl);

    assert(scon->opengl);

    if (!scon->real_window) {
        return;
    }

    sdl2_gl_acquire(scon);
    surface_gl_update_texture(scon->gls, scon->surface, x, y, w, h);
    scon->updates++;
}

void sdl2_gl_switch(DisplayChangeListener *dcl,
                    DisplaySurface *new_surface)
{
    struct sdl2_console *scon = container_of(dcl, struct sdl2_console, dcl);
    DisplaySurface *old_surface = scon->surface;

    assert(scon->opengl);

    sdl2_gl_acquire(scon);
    surface_gl_destroy_texture(scon->gls, scon->surface);

    scon->surface = new_surface;

    if (surface_is_placeholder(new_surface) && qemu_console_get_index(dcl->con)) {
        qemu_gl_fini_shader(scon->gls);
        scon->gls = NULL;
        sdl2_window_destroy(scon);
        return;
    }

    if (!scon->real_window) {
        sdl2_window_create(scon);
        scon->gls = qemu_gl_init_shader();
    } else if (old_surface &&
               ((surface_width(old_surface)  != surface_width(new_surface)) ||
                (surface_height(old_surface) != surface_height(new_surface)))) {
        sdl2_window_resize(scon);
    }

    surface_gl_create_texture(scon->gls, scon->surface);
}

void sdl2_gl_refresh(DisplayChangeListener *dcl)
{
    struct sdl2_console *scon = container_of(dcl, struct sdl2_console, dcl);

    assert(scon->opengl);

    qemu_console_hw_update(dcl->con);
    if (scon->updates && scon->real_window) {
        scon->updates = 0;
        sdl2_gl_render_surface(scon);
    }
    sdl2_poll_events(scon);
    /* fvm3dx: the bars follow the pointer while the guest shows no new picture. */
    if (scon->real_window && sdl2_view_needs_draw(scon)) {
        sdl2_gl_redraw(scon);
    }
}

void sdl2_gl_redraw(struct sdl2_console *scon)
{
    assert(scon->opengl);

    if (scon->scanout_mode) {
        /* sdl2_gl_scanout_flush actually only care about
         * the first argument. */
        return sdl2_gl_scanout_flush(&scon->dcl, 0, 0, 0, 0);
    }
    if (scon->surface) {
        sdl2_gl_render_surface(scon);
    }
}

QEMUGLContext sdl2_gl_create_context(DisplayGLCtx *dgc,
                                     QEMUGLParams *params)
{
    struct sdl2_console *scon = container_of(dgc, struct sdl2_console, dgc);
    SDL_GLContext ctx, current_ctx;

    assert(scon->opengl);

    current_ctx = SDL_GL_GetCurrentContext();

    sdl2_gl_acquire(scon);

    SDL_GL_SetAttribute(SDL_GL_SHARE_WITH_CURRENT_CONTEXT, 1);
    if (scon->opts->gl == DISPLAY_GL_MODE_ON ||
        scon->opts->gl == DISPLAY_GL_MODE_CORE) {
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK,
                            SDL_GL_CONTEXT_PROFILE_CORE);
    } else if (scon->opts->gl == DISPLAY_GL_MODE_ES) {
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK,
                            SDL_GL_CONTEXT_PROFILE_ES);
    }
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, params->major_ver);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, params->minor_ver);

    ctx = SDL_GL_CreateContext(scon->real_window);

    /* If SDL fail to create a GL context and we use the "on" flag,
     * then try to fallback to GLES.
     */
    if (!ctx && scon->opts->gl == DISPLAY_GL_MODE_ON) {
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK,
                            SDL_GL_CONTEXT_PROFILE_ES);
        ctx = SDL_GL_CreateContext(scon->real_window);
    }

    SDL_GL_MakeCurrent(scon->real_window, current_ctx);

    return (QEMUGLContext)ctx;
}

void sdl2_gl_destroy_context(DisplayGLCtx *dgc, QEMUGLContext ctx)
{
    SDL_GLContext sdlctx = (SDL_GLContext)ctx;

    SDL_GL_DeleteContext(sdlctx);
}

int sdl2_gl_make_context_current(DisplayGLCtx *dgc,
                                 QEMUGLContext ctx)
{
    struct sdl2_console *scon = container_of(dgc, struct sdl2_console, dgc);
    SDL_GLContext sdlctx = (SDL_GLContext)ctx;

    assert(scon->opengl);

    return SDL_GL_MakeCurrent(scon->real_window, sdlctx);
}

void sdl2_gl_scanout_disable(DisplayChangeListener *dcl)
{
    struct sdl2_console *scon = container_of(dcl, struct sdl2_console, dcl);

    assert(scon->opengl);
#ifdef WIN32
    scon->late_dmabuf = NULL;
    scon->late_flush = false;
    if (scon->real_window) {
        sdl2_gl_acquire(scon);
    }
#endif
    scon->w = 0;
    scon->h = 0;
    sdl2_set_scanout_mode(scon, false);
}

void sdl2_gl_scanout_texture(DisplayChangeListener *dcl,
                             uint32_t backing_id,
                             bool backing_y_0_top,
                             uint32_t backing_width,
                             uint32_t backing_height,
                             uint32_t x, uint32_t y,
                             uint32_t w, uint32_t h,
                             void *d3d_tex2d)
{
    struct sdl2_console *scon = container_of(dcl, struct sdl2_console, dcl);

    assert(scon->opengl);
    scon->x = x;
    scon->y = y;
    scon->w = w;
    scon->h = h;
    scon->y0_top = backing_y_0_top;

    sdl2_gl_acquire(scon);

    sdl2_set_scanout_mode(scon, true);
    egl_fb_setup_for_tex(&scon->guest_fb, backing_width, backing_height,
                         backing_id, false);
}

/* A scanout whose first row is the picture's last one is turned over. */
static void sdl2_gl_turn_over(DisplaySurface *picture)
{
    int stride = surface_stride(picture);
    int height = surface_height(picture);
    uint8_t *rows = surface_data(picture);
    g_autofree uint8_t *kept_row = g_malloc(stride);
    for (int upper = 0; upper < height / 2; upper++) {
        int lower = height - 1 - upper;
        uint8_t *upper_row = rows + (size_t)upper * stride;
        uint8_t *lower_row = rows + (size_t)lower * stride;
        memcpy(kept_row, upper_row, stride);
        memcpy(upper_row, lower_row, stride);
        memcpy(lower_row, kept_row, stride);
    }
}

bool sdl2_gl_save_picture(struct sdl2_console *scon, const char *filename, Error **errp)
{
    bool shows_scanout = scon->scanout_mode && scon->guest_fb.framebuffer != 0;
    if (!shows_scanout) {
        bool surface_saved = qemu_console_save_png(filename, scon->surface, errp);
        return surface_saved;
    }
    sdl2_gl_acquire(scon);
    DisplaySurface *picture = qemu_create_displaysurface(scon->guest_fb.width, scon->guest_fb.height);
    egl_fb_read(picture, &scon->guest_fb);
    if (scon->y0_top) {
        sdl2_gl_turn_over(picture);
    }
    bool saved = qemu_console_save_png(filename, picture, errp);
    qemu_free_displaysurface(picture);
    return saved;
}

void sdl2_gl_scanout_flush(DisplayChangeListener *dcl,
                           uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    struct sdl2_console *scon = container_of(dcl, struct sdl2_console, dcl);
    int ww, wh;

    assert(scon->opengl);
    if (!scon->scanout_mode) {
        return;
    }
    if (!scon->guest_fb.framebuffer) {
        return;
    }
#ifdef WIN32
    if (sdl2_gl_swapping(scon)) {
        scon->late_flush = true;
        return;
    }
#endif

    sdl2_gl_acquire(scon);

    SDL_GetWindowSize(scon->real_window, &ww, &wh);
    /* fvm3dx: into the picture's rectangle (sdl2_picture_rectangle()), GL counts its rows from the bottom; the bars egl_fb_blit() clears are black. */
    SDL_Rect picture;
    sdl2_picture_rectangle(scon, ww, wh, &picture);
    int picture_bottom = wh - picture.y - picture.h;
    egl_fb_setup_default(&scon->win_fb, picture.w, picture.h, picture.x, picture_bottom);
    const GLfloat black = 0.0f;
    glClearColor(black, black, black, black);
    egl_fb_blit(&scon->win_fb, &scon->guest_fb, !scon->y0_top);
    /* fvm3dx: what the console's holder draws over the picture, in the window's own pixels -- the fvm3dx Performance Monitor. */
    qemu_console_draw_overlay(scon->dcl.con, ww, wh, picture.x, picture.y, picture.w, picture.h);
    sdl2_view_draw(scon, ww, wh);

    sdl2_gl_swap(scon);
}

#ifdef CONFIG_GBM
void sdl2_gl_scanout_dmabuf(DisplayChangeListener *dcl,
                            QemuDmaBuf *dmabuf)
{
    struct sdl2_console *scon = container_of(dcl, struct sdl2_console, dcl);
    const int *fds;

    assert(scon->opengl);
    sdl2_gl_acquire(scon);

    egl_dmabuf_import_texture(dmabuf);
    if (!qemu_dmabuf_get_texture(dmabuf)) {
        fds = qemu_dmabuf_get_fds(dmabuf, NULL);
        error_report("%s: failed fd=%d", __func__, fds ? fds[0] : -1);
        return;
    }

    sdl2_gl_scanout_texture(dcl, qemu_dmabuf_get_texture(dmabuf), false,
                            qemu_dmabuf_get_width(dmabuf),
                            qemu_dmabuf_get_height(dmabuf),
                            0, 0,
                            qemu_dmabuf_get_width(dmabuf),
                            qemu_dmabuf_get_height(dmabuf),
                            NULL);

    if (qemu_dmabuf_get_allow_fences(dmabuf)) {
        scon->guest_fb.dmabuf = dmabuf;
    }
}

void sdl2_gl_release_dmabuf(DisplayChangeListener *dcl,
                            QemuDmaBuf *dmabuf)
{
    egl_dmabuf_release_texture(dmabuf);
}

bool sdl2_gl_has_dmabuf(DisplayChangeListener *dcl)
{
    struct sdl2_console *scon = container_of(dcl, struct sdl2_console, dcl);

    return scon->has_dmabuf;
}
#endif

#ifdef WIN32
/*
 * fvm3dx: Windows has no dmabufs, but the device hands its pictures over as QemuDmaBuf there too, with the pixels in the host's memory
 * (qemu_dmabuf_set_pixels()). Every call puts them into the texture that belongs to the QemuDmaBuf.
 */
void sdl2_gl_scanout_dmabuf(DisplayChangeListener *dcl, QemuDmaBuf *dmabuf)
{
    struct sdl2_console *scon = container_of(dcl, struct sdl2_console, dcl);
    const GLint base_level = 0;
    const GLint origin = 0;
    const GLint no_border = 0;
    const GLint tight_rows = 0;
    const GLint row_alignment = 4;
    const bool y0_top = false;

    assert(scon->opengl);
    void *pixels = qemu_dmabuf_get_pixels(dmabuf);
    if (pixels == NULL) {
        return;
    }
    if (sdl2_gl_swapping(scon)) {
        /* The device keeps the picture until it has handed over the next one. The first one of all sets the scanout up, so it waits. */
        if (scon->scanout_mode) {
            scon->late_dmabuf = dmabuf;
            return;
        }
    }
    scon->late_dmabuf = NULL;
    sdl2_gl_acquire(scon);
    uint32_t width = qemu_dmabuf_get_width(dmabuf);
    uint32_t height = qemu_dmabuf_get_height(dmabuf);
    GLuint texture = qemu_dmabuf_get_texture(dmabuf);
    if (texture == 0) {
        glGenTextures(1, &texture);
        glBindTexture(GL_TEXTURE_2D, texture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexImage2D(GL_TEXTURE_2D, base_level, GL_RGBA8, width, height, no_border, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        qemu_dmabuf_set_texture(dmabuf, texture);
    }
    glBindTexture(GL_TEXTURE_2D, texture);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, tight_rows);
    glPixelStorei(GL_UNPACK_ALIGNMENT, row_alignment);
    glTexSubImage2D(GL_TEXTURE_2D, base_level, origin, origin, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    sdl2_gl_scanout_texture(dcl, texture, y0_top, width, height, origin, origin, width, height, NULL);
}

void sdl2_gl_release_dmabuf(DisplayChangeListener *dcl, QemuDmaBuf *dmabuf)
{
    struct sdl2_console *scon = container_of(dcl, struct sdl2_console, dcl);
    GLuint texture = qemu_dmabuf_get_texture(dmabuf);
    if (scon->late_dmabuf == dmabuf) {
        scon->late_dmabuf = NULL;
    }
    if (texture == 0) {
        return;
    }
    sdl2_gl_acquire(scon);
    glDeleteTextures(1, &texture);
    qemu_dmabuf_set_texture(dmabuf, 0);
}

bool sdl2_gl_has_dmabuf(DisplayChangeListener *dcl)
{
    struct sdl2_console *scon = container_of(dcl, struct sdl2_console, dcl);

    return scon->has_dmabuf;
}
#endif

#ifdef WIN32
/*
 * fvm3dx: before libepoxy looks up a GL function, it asks EGL whether one of its contexts is current, and calls address 0 where there is no
 * libEGL.dll. These answers take the place of the DLL: none is current. epoxy then asks WGL.
 */
static EGLDisplay EGLAPIENTRY sdl2_gl_no_current_display(void)
{
    return EGL_NO_DISPLAY;
}

static EGLContext EGLAPIENTRY sdl2_gl_no_current_context(void)
{
    return EGL_NO_CONTEXT;
}

static EGLBoolean EGLAPIENTRY sdl2_gl_refuse_context_query(EGLDisplay display, EGLContext context, EGLint attribute, EGLint *value)
{
    return EGL_FALSE;
}

static EGLint EGLAPIENTRY sdl2_gl_no_error(void)
{
    return EGL_SUCCESS;
}

static void sdl2_gl_answer_epoxy(void)
{
    epoxy_eglGetCurrentDisplay = sdl2_gl_no_current_display;
    epoxy_eglGetCurrentContext = sdl2_gl_no_current_context;
    epoxy_eglQueryContext = sdl2_gl_refuse_context_query;
    epoxy_eglGetError = sdl2_gl_no_error;
}
#endif

void sdl2_gl_console_init(struct sdl2_console *scon)
{
    bool hidden = scon->hidden;

#ifdef WIN32
    sdl2_gl_answer_epoxy();
#endif
    scon->hidden = true;
    scon->surface = qemu_create_displaysurface(1, 1);
    sdl2_window_create(scon);

    /*
     * QEMU checks whether console supports dma-buf before switching
     * to the console.  To break this chicken-egg problem we pre-check
     * dma-buf availability beforehand using a dummy SDL window.
     */
#ifdef WIN32
    /* fvm3dx: pictures in the host's memory, see sdl2_gl_scanout_dmabuf(). */
    scon->has_dmabuf = true;
#else
    scon->has_dmabuf = qemu_egl_has_dmabuf();
#endif

    sdl2_window_destroy(scon);
    qemu_free_displaysurface(scon->surface);

    scon->surface = NULL;
    scon->hidden = hidden;
}
