#ifndef CONSOLE_H
#define CONSOLE_H

#include "ui/qemu-pixman.h"
#include "qom/object.h"
#include "qemu/notify.h"
#include "qapi/qapi-types-ui.h"
#include "ui/input.h"
#include "ui/surface.h"
#include "ui/dmabuf.h"

#define TYPE_QEMU_CONSOLE "qemu-console"
OBJECT_DECLARE_TYPE(QemuConsole, QemuConsoleClass, QEMU_CONSOLE)

#define TYPE_QEMU_GRAPHIC_CONSOLE "qemu-graphic-console"
OBJECT_DECLARE_SIMPLE_TYPE(QemuGraphicConsole, QEMU_GRAPHIC_CONSOLE)

#define TYPE_QEMU_TEXT_CONSOLE "qemu-text-console"
OBJECT_DECLARE_SIMPLE_TYPE(QemuTextConsole, QEMU_TEXT_CONSOLE)

#define TYPE_QEMU_FIXED_TEXT_CONSOLE "qemu-fixed-text-console"
OBJECT_DECLARE_SIMPLE_TYPE(QemuFixedTextConsole, QEMU_FIXED_TEXT_CONSOLE)

#define QEMU_IS_GRAPHIC_CONSOLE(c) \
    object_dynamic_cast(OBJECT(c), TYPE_QEMU_GRAPHIC_CONSOLE)

#define QEMU_IS_TEXT_CONSOLE(c) \
    object_dynamic_cast(OBJECT(c), TYPE_QEMU_TEXT_CONSOLE)

#define QEMU_IS_FIXED_TEXT_CONSOLE(c) \
    object_dynamic_cast(OBJECT(c), TYPE_QEMU_FIXED_TEXT_CONSOLE)

/* identical to the ps/2 keyboard bits */
#define QEMU_SCROLL_LOCK_LED (1 << 0)
#define QEMU_NUM_LOCK_LED    (1 << 1)
#define QEMU_CAPS_LOCK_LED   (1 << 2)

/* in ms */
#define GUI_REFRESH_INTERVAL_DEFAULT    30
#define GUI_REFRESH_INTERVAL_IDLE     3000

/* Color number is match to standard vga palette */
enum qemu_color_names {
    QEMU_COLOR_BLACK   = 0,
    QEMU_COLOR_BLUE    = 1,
    QEMU_COLOR_GREEN   = 2,
    QEMU_COLOR_CYAN    = 3,
    QEMU_COLOR_RED     = 4,
    QEMU_COLOR_MAGENTA = 5,
    QEMU_COLOR_YELLOW  = 6,
    QEMU_COLOR_WHITE   = 7
};
/* Convert to curses char attributes */
#define ATTR2CHTYPE(c, fg, bg, bold) \
    ((bold) << 21 | (bg) << 11 | (fg) << 8 | (c))

bool qemu_mouse_set(int index, Error **errp);

/* keysym is a unicode code except for special keys (see QEMU_KEY_xxx
   constants) */
#define QEMU_KEY_ESC1(c) ((c) | 0xe100)
#define QEMU_KEY_TAB        0x0009
#define QEMU_KEY_BACKSPACE  0x007f
#define QEMU_KEY_UP         QEMU_KEY_ESC1('A')
#define QEMU_KEY_DOWN       QEMU_KEY_ESC1('B')
#define QEMU_KEY_RIGHT      QEMU_KEY_ESC1('C')
#define QEMU_KEY_LEFT       QEMU_KEY_ESC1('D')
#define QEMU_KEY_HOME       QEMU_KEY_ESC1(1)
#define QEMU_KEY_END        QEMU_KEY_ESC1(4)
#define QEMU_KEY_PAGEUP     QEMU_KEY_ESC1(5)
#define QEMU_KEY_PAGEDOWN   QEMU_KEY_ESC1(6)
#define QEMU_KEY_DELETE     QEMU_KEY_ESC1(3)

#define QEMU_KEY_CTRL_UP         0xe400
#define QEMU_KEY_CTRL_DOWN       0xe401
#define QEMU_KEY_CTRL_LEFT       0xe402
#define QEMU_KEY_CTRL_RIGHT      0xe403
#define QEMU_KEY_CTRL_HOME       0xe404
#define QEMU_KEY_CTRL_END        0xe405
#define QEMU_KEY_CTRL_PAGEUP     0xe406
#define QEMU_KEY_CTRL_PAGEDOWN   0xe407

void qemu_text_console_put_keysym(QemuTextConsole *s, int keysym);
bool qemu_text_console_put_linux(QemuTextConsole *s, unsigned int lnx,
                                 bool ctrl);
void qemu_text_console_put_string(QemuTextConsole *s, const char *str, int len);

/* consoles */

struct QemuConsoleClass {
    ObjectClass parent_class;

    char * (*get_label)(const QemuConsole *con);
};

typedef struct ScanoutTexture {
    uint32_t backing_id;
    bool backing_y_0_top;
    uint32_t backing_width;
    uint32_t backing_height;
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
    void *d3d_tex2d;
} ScanoutTexture;

typedef struct QemuUIInfo {
    /* physical dimension */
    uint16_t width_mm;
    uint16_t height_mm;
    /* geometry */
    int       xoff;
    int       yoff;
    uint32_t  width;
    uint32_t  height;
    uint32_t  refresh_rate;
} QemuUIInfo;

/* cursor data format is 32bit RGBA */
typedef struct QEMUCursor {
    uint16_t            width, height;
    int                 hot_x, hot_y;
    int                 refcount;
    uint32_t            data[];
} QEMUCursor;

QEMUCursor *cursor_alloc(uint16_t width, uint16_t height);

/*
 * A cursor may be shared between the main loop, a vCPU thread and a
 * display backend's own thread, so the refcount is atomic and these two
 * may be called from any of them.  The object itself is not otherwise
 * thread-safe: take a reference before publishing the pointer anywhere
 * another thread can reach it, and never dereference a cursor you do
 * not hold a reference to.
 */
QEMUCursor *cursor_ref(QEMUCursor *c);
void cursor_unref(QEMUCursor *c);
QEMUCursor *cursor_builtin_hidden(void);
QEMUCursor *cursor_builtin_left_ptr(void);
void cursor_print_ascii_art(QEMUCursor *c, const char *prefix);
int cursor_get_mono_bpl(QEMUCursor *c);
void cursor_set_mono(QEMUCursor *c,
                     uint32_t foreground, uint32_t background, uint8_t *image,
                     int transparent, uint8_t *mask);
void cursor_get_mono_mask(QEMUCursor *c, int transparent, uint8_t *mask);

typedef void *QEMUGLContext;
typedef struct QEMUGLParams QEMUGLParams;

struct QEMUGLParams {
    int major_ver;
    int minor_ver;
};

enum display_scanout {
    SCANOUT_NONE,
    SCANOUT_SURFACE,
    SCANOUT_TEXTURE,
    SCANOUT_DMABUF,
};

typedef struct DisplayScanout {
    enum display_scanout kind;
    union {
        /* DisplaySurface *surface; is kept in QemuConsole */
        ScanoutTexture texture;
        QemuDmaBuf *dmabuf;
    };
} DisplayScanout;

typedef struct DisplayState DisplayState;
typedef struct DisplayGLCtx DisplayGLCtx;

typedef struct DisplayChangeListenerOps {
    const char *dpy_name;

    /* optional */
    void (*dpy_refresh)(DisplayChangeListener *dcl);

    /* optional */
    void (*dpy_gfx_update)(DisplayChangeListener *dcl,
                           int x, int y, int w, int h);
    /* optional */
    void (*dpy_gfx_switch)(DisplayChangeListener *dcl,
                           struct DisplaySurface *new_surface);
    /* optional */
    bool (*dpy_gfx_check_format)(DisplayChangeListener *dcl,
                                 pixman_format_code_t format);

    /* optional */
    void (*dpy_text_cursor)(DisplayChangeListener *dcl,
                            int x, int y);
    /* optional */
    void (*dpy_text_resize)(DisplayChangeListener *dcl,
                            int w, int h);
    /* optional */
    void (*dpy_text_update)(DisplayChangeListener *dcl,
                            int x, int y, int w, int h);

    /* optional */
    void (*dpy_mouse_set)(DisplayChangeListener *dcl,
                          int x, int y, bool on);
    /* optional */
    void (*dpy_cursor_define)(DisplayChangeListener *dcl,
                              QEMUCursor *cursor);

    /* required if GL */
    void (*dpy_gl_scanout_disable)(DisplayChangeListener *dcl);
    /* required if GL */
    void (*dpy_gl_scanout_texture)(DisplayChangeListener *dcl,
                                   uint32_t backing_id,
                                   bool backing_y_0_top,
                                   uint32_t backing_width,
                                   uint32_t backing_height,
                                   uint32_t x, uint32_t y,
                                   uint32_t w, uint32_t h,
                                   void *d3d_tex2d);
    /* optional (default to true if has dpy_gl_scanout_dmabuf) */
    bool (*dpy_has_dmabuf)(DisplayChangeListener *dcl);
    /* optional */
    void (*dpy_gl_scanout_dmabuf)(DisplayChangeListener *dcl,
                                  QemuDmaBuf *dmabuf);
    /* optional */
    void (*dpy_gl_cursor_dmabuf)(DisplayChangeListener *dcl,
                                 QemuDmaBuf *dmabuf, bool have_hot,
                                 uint32_t hot_x, uint32_t hot_y);
    /* optional */
    void (*dpy_gl_cursor_position)(DisplayChangeListener *dcl,
                                   uint32_t pos_x, uint32_t pos_y);
    /* optional */
    void (*dpy_gl_release_dmabuf)(DisplayChangeListener *dcl,
                                  QemuDmaBuf *dmabuf);
    /* required if GL */
    void (*dpy_gl_update)(DisplayChangeListener *dcl,
                          uint32_t x, uint32_t y, uint32_t w, uint32_t h);

} DisplayChangeListenerOps;

struct DisplayChangeListener {
    uint64_t update_interval;
    const DisplayChangeListenerOps *ops;
    DisplayState *ds;
    QemuConsole *con;

    QLIST_ENTRY(DisplayChangeListener) next;
};

typedef struct DisplayGLCtxOps {
    bool (*dpy_gl_ctx_is_compatible_dcl)(DisplayGLCtx *dgc,
                                         DisplayChangeListener *dcl);
    QEMUGLContext (*dpy_gl_ctx_create)(DisplayGLCtx *dgc,
                                       QEMUGLParams *params);
    void (*dpy_gl_ctx_destroy)(DisplayGLCtx *dgc,
                               QEMUGLContext ctx);
    int (*dpy_gl_ctx_make_current)(DisplayGLCtx *dgc,
                                   QEMUGLContext ctx);
    void (*dpy_gl_ctx_create_texture)(DisplayGLCtx *dgc,
                                      DisplaySurface *surface);
    void (*dpy_gl_ctx_destroy_texture)(DisplayGLCtx *dgc,
                                      DisplaySurface *surface);
    void (*dpy_gl_ctx_update_texture)(DisplayGLCtx *dgc,
                                      DisplaySurface *surface,
                                      int x, int y, int w, int h);
} DisplayGLCtxOps;

struct DisplayGLCtx {
    const DisplayGLCtxOps *ops;
#ifdef CONFIG_OPENGL
    QemuGLShader *gls; /* optional shared shader */
#endif
};

DisplayState *init_displaystate(void);

void qemu_console_register_listener(QemuConsole *con,
                                    DisplayChangeListener *dcl,
                                    const DisplayChangeListenerOps *ops);
void qemu_console_listener_set_refresh(DisplayChangeListener *dcl,
                                       uint64_t interval);
void qemu_console_unregister_listener(DisplayChangeListener *dcl);

bool qemu_console_ui_info_supported(const QemuConsole *con);
const QemuUIInfo *qemu_console_get_ui_info(const QemuConsole *con);
int qemu_console_set_ui_info(QemuConsole *con, QemuUIInfo *info, bool delay);

void qemu_console_update(QemuConsole *con, int x, int y, int w, int h);
void qemu_console_update_full(QemuConsole *con);
/*
 * fvm3dx: an update for the displays alone, never for a device holding the console -- what a display calls after it has read a GL scanout back
 * into its surface (egl-headless), so the others sharing that surface (VNC) show it.
 */
void qemu_console_update_displays(QemuConsole *con, int x, int y, int w, int h);

/*
 * fvm3dx: a device takes over the output of a graphic console that belongs to another device, such as the VGA. While it holds the console,
 * the console's 2D updates and its gl_block go to the device instead of the displays and the hardware; the device shows the console through
 * the GL scanout calls. The device that owns the console keeps seeing its surface and its size (qemu_console_surface(), qemu_console_get_width())
 * as if no scanout were shown. The displays get a surface of their own meanwhile, of the size of the owner's, so their windows keep following
 * the guest's mode: a display that reads the scanout back into its surface (egl-headless) must not write into the owner's, which can be guest
 * memory -- the standard VGA shares its video memory as the surface in its 16 and 32 bit modes.
 */
typedef struct QemuConsoleTakeoverOps {
    void (*gfx_update)(void *opaque, DisplaySurface *surface, int x, int y, int w, int h);
    void (*gl_block)(void *opaque, bool block);
    /*
     * fvm3dx: what the holder draws over the picture in a GL display's window (qemu_console_draw_overlay()), in the window's pixels with the
     * origin top left, and where in the window the picture lies (picture_x, picture_y, picture_width, picture_height); NULL draws nothing.
     */
    void (*draw_overlay)(void *opaque, int window_width, int window_height, int picture_x, int picture_y, int picture_width, int picture_height);
} QemuConsoleTakeoverOps;

/* fvm3dx: writes a picture a display read back from what it shows, such as a GL scanout, which QMP's screendump does not see. */
bool qemu_console_save_png(const char *filename, DisplaySurface *picture, Error **errp);

/* ops NULL gives the console back; the caller then asks for a full update, so the displays fetch the whole surface again. */
void qemu_console_set_takeover(QemuConsole *con, const QemuConsoleTakeoverOps *ops, void *opaque);

/*
 * fvm3dx: a GL display calls this after it drew the console's scanout into its window and before it shows the window, with the window's GL
 * context current and its default framebuffer bound for drawing. The console's holder may draw over the picture -- the fvm3dx Performance
 * Monitor does -- and leaves no program, vertex array, texture or blending of its own bound or on. Without a holder it does nothing.
 */
void qemu_console_draw_overlay(QemuConsole *con, int window_width, int window_height, int picture_x, int picture_y, int picture_width, int picture_height);

/*
 * fvm3dx: how a display fits the console's picture into a window of another shape, such as a 4:3 guest mode on a 16:9 screen in full screen.
 * UNSET leaves it to the display (SDL with OpenGL keeps the aspect ratio of a surface and stretches a scanout); ASPECT keeps the aspect ratio
 * with black bars, STRETCH fills the window. A display that follows it maps absolute pointer positions through the same rectangle.
 */
typedef enum QemuConsoleScaling {
    QEMU_CONSOLE_SCALING_UNSET,
    QEMU_CONSOLE_SCALING_ASPECT,
    QEMU_CONSOLE_SCALING_STRETCH,
} QemuConsoleScaling;

void qemu_console_set_scaling(QemuConsole *con, QemuConsoleScaling scaling);
QemuConsoleScaling qemu_console_get_scaling(QemuConsole *con);

/*
 * fvm3dx: a part of a scanout that a display following ASPECT fills its window with, keeping the part's aspect ratio; the rest of the picture
 * lies outside the window, and absolute pointer positions go through the same mapping. In the scanout's pixels, origin top left; a width or
 * height of 0 shows the whole picture again. Giving the console back clears it.
 */
void qemu_console_set_zoom(QemuConsole *con, int x, int y, int width, int height);
bool qemu_console_get_zoom(QemuConsole *con, int *x, int *y, int *width, int *height);

/*
 * fvm3dx: a device's own hotkeys. A GL display hands the device Ctrl+Alt (the grab modifier) and a key QEMU itself does not use -- T, which
 * switches fvm3dx's frame capture -- on the main loop; the handler returns true when it took the key, which then does not reach the guest. It
 * works whether or not the device holds a console. One device at a time; a NULL handler lets go.
 */
typedef bool (*QemuDeviceHotkeyHandler)(void *opaque, char key);
void qemu_console_set_device_hotkey(QemuDeviceHotkeyHandler handler, void *opaque);
bool qemu_console_device_hotkey(char key);

void qemu_console_set_surface(QemuConsole *con,
                              DisplaySurface *surface);
void qemu_console_text_set_cursor(QemuConsole *con, int x, int y);
void qemu_console_text_update(QemuConsole *con, int x, int y, int w, int h);
void qemu_console_text_resize(QemuConsole *con, int w, int h);
void qemu_console_set_mouse(QemuConsole *con, int x, int y, bool on);
void qemu_console_set_cursor(QemuConsole *con, QEMUCursor *cursor);
bool qemu_console_check_format(QemuConsole *con,
                               pixman_format_code_t format);

void qemu_console_gl_scanout_disable(QemuConsole *con);
void qemu_console_gl_scanout_texture(QemuConsole *con,
                                     uint32_t backing_id, bool backing_y_0_top,
                                     uint32_t backing_width, uint32_t backing_height,
                                     uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                                     void *d3d_tex2d);
void qemu_console_gl_scanout_dmabuf(QemuConsole *con,
                                    QemuDmaBuf *dmabuf);
void qemu_console_gl_cursor_dmabuf(QemuConsole *con, QemuDmaBuf *dmabuf,
                                   bool have_hot, uint32_t hot_x, uint32_t hot_y);
void qemu_console_gl_cursor_position(QemuConsole *con,
                                     uint32_t pos_x, uint32_t pos_y);
void qemu_console_gl_release_dmabuf(QemuConsole *con,
                                    QemuDmaBuf *dmabuf);
void qemu_console_gl_update(QemuConsole *con,
                            uint32_t x, uint32_t y, uint32_t w, uint32_t h);

QEMUGLContext qemu_console_gl_ctx_create(QemuConsole *con,
                                         QEMUGLParams *params);
void qemu_console_gl_ctx_destroy(QemuConsole *con, QEMUGLContext ctx);
int qemu_console_gl_ctx_make_current(QemuConsole *con, QEMUGLContext ctx);

bool qemu_console_has_gl(QemuConsole *con);

enum {
    GRAPHIC_FLAGS_NONE     = 0,
    /* require a console/display with GL callbacks */
    GRAPHIC_FLAGS_GL       = 1 << 0,
    /* require a console/display with DMABUF import */
    GRAPHIC_FLAGS_DMABUF   = 1 << 1,
};

typedef struct GraphicHwOps {
    int (*get_flags)(void *opaque); /* optional, default 0 */
    void (*invalidate)(void *opaque);
    /*
     * Returns true if the update is handled synchronously, false if deferred
     * and graphic_hw_update_done() will be called when ready (to resume waiting
     * tasks/coroutines).
     * Optional.
     */
    bool (*gfx_update)(void *opaque);
    void (*text_update)(void *opaque, uint32_t *text);
    void (*ui_info)(void *opaque, uint32_t head, QemuUIInfo *info);
    void (*gl_block)(void *opaque, bool block);
} GraphicHwOps;

QemuConsole *qemu_graphic_console_create(DeviceState *dev, uint32_t head,
                                         const GraphicHwOps *ops,
                                         void *opaque);
void qemu_graphic_console_set_hwops(QemuConsole *con,
                                    const GraphicHwOps *hw_ops,
                                    void *opaque);
void qemu_graphic_console_close(QemuConsole *con);

void qemu_console_hw_update(QemuConsole *con);
void qemu_console_hw_update_done(QemuConsole *con);
void qemu_console_hw_invalidate(QemuConsole *con);
void qemu_console_hw_text_update(QemuConsole *con, uint32_t *chardata);
void qemu_console_hw_gl_block(QemuConsole *con, bool block);

void qemu_console_early_init(void);

void qemu_console_set_display_gl_ctx(QemuConsole *con, DisplayGLCtx *ctx);

QemuConsole *qemu_console_lookup_default(void);
QemuConsole *qemu_console_lookup_by_index(unsigned int index);
QemuConsole *qemu_console_lookup_by_device(DeviceState *dev, uint32_t head);
QemuConsole *qemu_console_lookup_by_device_name(const char *device_id,
                                                uint32_t head, Error **errp);
QEMUCursor *qemu_console_get_cursor(QemuConsole *con);
bool qemu_console_is_graphic(QemuConsole *con);
bool qemu_console_is_fixedsize(QemuConsole *con);
bool qemu_console_is_gl_blocked(QemuConsole *con);
char *qemu_console_get_label(QemuConsole *con);
int qemu_console_get_index(QemuConsole *con);
uint32_t qemu_console_get_head(QemuConsole *con);
int qemu_console_get_width(QemuConsole *con, int fallback);
int qemu_console_get_height(QemuConsole *con, int fallback);
/* Return the low-level window id for the console */
int qemu_console_get_window_id(QemuConsole *con);
/* Set the low-level window id for the console */
void qemu_console_set_window_id(QemuConsole *con, int window_id);

void qemu_console_resize(QemuConsole *con, int width, int height);
DisplaySurface *qemu_console_surface(QemuConsole *con);
/*
 * fvm3dx: what the console shows, for a screendump: on a held console the displays' own surface once a display has read the scanout back into it
 * (egl-headless), otherwise qemu_console_surface().
 */
DisplaySurface *qemu_console_shown_surface(QemuConsole *con);
void coroutine_fn qemu_console_co_wait_update(QemuConsole *con);

/* console-gl.c */
#ifdef CONFIG_OPENGL
bool console_gl_check_format(DisplayChangeListener *dcl,
                             pixman_format_code_t format);
void surface_gl_create_texture(QemuGLShader *gls,
                               DisplaySurface *surface);
bool surface_gl_create_texture_from_fd(DisplaySurface *surface,
                                       int fd, uint32_t *texture,
                                       uint32_t *mem_obj);
void surface_gl_update_texture(QemuGLShader *gls,
                               DisplaySurface *surface,
                               int x, int y, int w, int h);
void surface_gl_render_texture(QemuGLShader *gls,
                               DisplaySurface *surface);
void surface_gl_destroy_texture(QemuGLShader *gls,
                               DisplaySurface *surface);
void surface_gl_setup_viewport(QemuGLShader *gls,
                               DisplaySurface *surface,
                               int ww, int wh);
#endif

typedef struct QemuDisplay QemuDisplay;

struct QemuDisplay {
    DisplayType type;
    void (*early_init)(DisplayOptions *opts);
    void (*init)(DisplayState *ds, DisplayOptions *opts);
    void (*cleanup)(void);
    const char *vc;
};

void qemu_display_register(QemuDisplay *ui);
bool qemu_display_find_default(DisplayOptions *opts);
void qemu_display_early_init(DisplayOptions *opts);
void qemu_display_init(DisplayState *ds, DisplayOptions *opts);
const char *qemu_display_get_vc(DisplayOptions *opts);
void qemu_display_cleanup(void);
void qemu_display_help(void);

/*
 * Console notifications:
 * Handlers must be idempotent, it may notify multiple times.
 */
typedef enum {
    QEMU_CONSOLE_ADDED,
    QEMU_CONSOLE_REMOVED,
} QemuConsoleEventType;

typedef struct QemuConsoleEvent {
    QemuConsoleEventType type;
    QemuConsole *con;
} QemuConsoleEvent;

void qemu_console_add_notifier(Notifier *notifier);
void qemu_console_remove_notifier(Notifier *notifier);
void qemu_console_notify(QemuConsoleEventType type, QemuConsole *con);

/* vnc.c */
void vnc_display_add_client(const char *id, int csock, bool skipauth);
int vnc_display_password(const char *id, const char *password, Error **errp);
int vnc_display_pw_expire(const char *id, time_t expires);
void vnc_parse(const char *str);
int vnc_init_func(void *opaque, QemuOpts *opts, Error **errp);
bool vnc_display_reload_certs(const char *id,  Error **errp);
bool vnc_display_update(DisplayUpdateOptionsVNC *arg, Error **errp);
void vnc_cleanup(void);

#ifdef CONFIG_LINUX
/* udmabuf.c */
int udmabuf_fd(void);
#endif

/* util.c */
bool qemu_console_fill_device_address(QemuConsole *con,
                                      char *device_address,
                                      size_t size,
                                      Error **errp);

#endif
