#ifndef SDL2_H
#define SDL2_H

/* Avoid compiler warning because macro is redefined in SDL_syswm.h. */
#undef WIN32_LEAN_AND_MEAN

#include <SDL.h>

/* with Alpine / muslc SDL headers pull in directfb headers
 * which in turn trigger warning about redundant decls for
 * direct_waitqueue_deinit.
 */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wredundant-decls"

#include <SDL_syswm.h>

#pragma GCC diagnostic pop

#ifdef CONFIG_SDL_IMAGE
# include <SDL_image.h>
#endif

#include "ui/kbd-state.h"
#ifdef CONFIG_OPENGL
# include "ui/egl-helpers.h"
#endif

struct sdl2_console {
    DisplayGLCtx dgc;
    DisplayChangeListener dcl;
    DisplaySurface *surface;
    DisplayOptions *opts;
    SDL_Texture *texture;
    SDL_Window *real_window;
    SDL_Renderer *real_renderer;
    int idx;
    int last_vm_running; /* per console for caption reasons */
    int x, y, w, h;
    int hidden;
    int opengl;
    int updates;
    int idle_counter;
    int ignore_hotkeys;
    bool gui_keysym;
    SDL_GLContext winctx;
#ifdef WIN32
    /* fvm3dx: the thread that waits for the monitor's blank, see ui/sdl2-gl.c. */
    struct Sdl2Swapper *swapper;
    /* The picture that came while that thread was waiting; shown when it is done. */
    QemuDmaBuf *late_dmabuf;
    bool late_flush;
#endif
    QKbdState *kbd;
    bool has_dmabuf;
#ifdef CONFIG_OPENGL
    QemuGLShader *gls;
    egl_fb guest_fb;
    egl_fb win_fb;
    bool y0_top;
    bool scanout_mode;
    /* fvm3dx: the bars of fvm3dx View around the picture, NULL where the window has none (ui/fvm3dx-view/fvm3dx-view.h). */
    struct Fvm3dxView *view;
#endif
};

void sdl2_window_create(struct sdl2_console *scon);
/* fvm3dx: makes the window's context current; on Windows once the thread that swaps is done with it. */
void sdl2_gl_acquire(struct sdl2_console *scon);
void sdl2_window_destroy(struct sdl2_console *scon);
void sdl2_window_resize(struct sdl2_console *scon);
/* fvm3dx: where the console's picture goes in a window of window_width x window_height, origin top left (qemu_console_get_scaling()). */
void sdl2_picture_rectangle(struct sdl2_console *scon, int window_width, int window_height, SDL_Rect *rectangle);
/* fvm3dx: draws the bars of fvm3dx View over a window whose picture is drawn and whose context is current. */
void sdl2_view_draw(struct sdl2_console *scon, int window_width, int window_height);
/* fvm3dx: whether the bars changed since the window was drawn. */
bool sdl2_view_needs_draw(struct sdl2_console *scon);
/* fvm3dx: writes the console's picture as the guest made it, without bars and overlay, as PNG. */
bool sdl2_gl_save_picture(struct sdl2_console *scon, const char *filename, Error **errp);
void sdl2_poll_events(struct sdl2_console *scon);
void sdl2_clipboard_init(void);
void sdl2_clipboard_update(void);

void sdl2_process_key(struct sdl2_console *scon,
                      SDL_KeyboardEvent *ev);
void sdl2_release_modifiers(struct sdl2_console *scon);

void sdl2_2d_update(DisplayChangeListener *dcl,
                    int x, int y, int w, int h);
void sdl2_2d_switch(DisplayChangeListener *dcl,
                    DisplaySurface *new_surface);
void sdl2_2d_refresh(DisplayChangeListener *dcl);
void sdl2_2d_redraw(struct sdl2_console *scon);
bool sdl2_2d_check_format(DisplayChangeListener *dcl,
                          pixman_format_code_t format);

void sdl2_gl_update(DisplayChangeListener *dcl,
                    int x, int y, int w, int h);
void sdl2_gl_switch(DisplayChangeListener *dcl,
                    DisplaySurface *new_surface);
void sdl2_gl_refresh(DisplayChangeListener *dcl);
void sdl2_gl_redraw(struct sdl2_console *scon);

QEMUGLContext sdl2_gl_create_context(DisplayGLCtx *dgc,
                                     QEMUGLParams *params);
void sdl2_gl_destroy_context(DisplayGLCtx *dgc, QEMUGLContext ctx);
int sdl2_gl_make_context_current(DisplayGLCtx *dgc,
                                 QEMUGLContext ctx);

void sdl2_gl_scanout_disable(DisplayChangeListener *dcl);
void sdl2_gl_scanout_texture(DisplayChangeListener *dcl,
                             uint32_t backing_id,
                             bool backing_y_0_top,
                             uint32_t backing_width,
                             uint32_t backing_height,
                             uint32_t x, uint32_t y,
                             uint32_t w, uint32_t h,
                             void *d3d_tex2d);
void sdl2_gl_scanout_flush(DisplayChangeListener *dcl,
                           uint32_t x, uint32_t y, uint32_t w, uint32_t h);
void sdl2_gl_scanout_dmabuf(DisplayChangeListener *dcl,
                            QemuDmaBuf *dmabuf);
void sdl2_gl_release_dmabuf(DisplayChangeListener *dcl,
                            QemuDmaBuf *dmabuf);
bool sdl2_gl_has_dmabuf(DisplayChangeListener *dcl);
void sdl2_gl_console_init(struct sdl2_console *scon);

#endif /* SDL2_H */
