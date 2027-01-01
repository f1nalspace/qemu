/*
 * QEMU SDL display driver
 *
 * Copyright (c) 2003 Fabrice Bellard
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
/* Ported SDL 1.2 code to 2.0 by Dave Airlie. */

#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/cutils.h"
#include "ui/console.h"
#include "ui/input.h"
#include "ui/sdl2.h"
#include "system/runstate.h"
#include "system/runstate-action.h"
#include "system/system.h"
#include "qemu/log.h"
#include "qemu/error-report.h"
#include "qemu-main.h"
#ifdef CONFIG_OPENGL
#include "fvm3dx-view/fvm3dx-view.h"
#include "fvm3dx-view/fvm3dx-view-commands.h"
#include "fvm3dx-view/fvm3dx-view-media.h"
#endif

#ifdef CONFIG_X11
#include <X11/Xlib.h>
#endif

static int sdl2_num_outputs;
static struct sdl2_console *sdl2_console;

static SDL_Surface *guest_sprite_surface;
static int gui_grab; /* if true, all keyboard/mouse events are grabbed */
static bool alt_grab;
static bool ctrl_grab;

static int gui_saved_grab;
static int gui_fullscreen;
static int gui_grab_code = KMOD_LALT | KMOD_LCTRL;
static SDL_Cursor *sdl_cursor_normal;
static SDL_Cursor *sdl_cursor_hidden;
static int absolute_enabled;

/*
 * fvm3dx: keeping the pointer in the window. QEMU's own gui_grab and the grab SDL really holds drift apart -- on a focus change, when the window
 * is hidden and shown again, on a resize -- and SDL keeps reporting the grab as held while the pointer walks out of the window. A guest with a
 * relative PS/2 mouse then loses the mouse at a game's start or its change of resolution, until a click or Ctrl+Alt+G.
 *
 * So the grab is put into force again whenever an event may have disturbed it, and the pointer is warped back to the middle of the window once it
 * leaves the middle half, the motion of that warp swallowed. On top of that the grab uses SDL's relative mouse mode, which delivers the mouse's raw
 * counts, unaccelerated -- what a game under real Windows gets. FVM3DX_RELATIVE_MOUSE=0 leaves relative mode off: the guest then gets the pointer
 * motion of the host desktop, with its acceleration, held in the window by the warps alone.
 */
/* The SDL3 name of the hint; behind sdl2-compat it reaches SDL3 unchanged. Without it SDL3 emulates our warps with relative mode of its own. */
#ifndef SDL_HINT_MOUSE_EMULATE_WARP_WITH_RELATIVE
#define SDL_HINT_MOUSE_EMULATE_WARP_WITH_RELATIVE "SDL_MOUSE_EMULATE_WARP_WITH_RELATIVE"
#endif

/* -1 until it is asked for; the menu of fvm3dx View switches it. */
static int relative_mouse_mode = -1;

static int relative_mouse_mode_wanted(void)
{
    if (relative_mouse_mode < 0) {
        const char *value = getenv("FVM3DX_RELATIVE_MOUSE");
        relative_mouse_mode = (value && *value == '0') ? 0 : 1;
    }
    return relative_mouse_mode;
}

static bool relative_mouse_mode_applies(struct sdl2_console *scon)
{
    bool applies = relative_mouse_mode_wanted() && !qemu_input_is_absolute(scon->dcl.con) && !absolute_enabled;
    return applies;
}

/*
 * fvm3dx: FVM3DX_WINDOW_CLOSE=powerdown makes the close button of a graphic console's window the guest's power button: an ACPI power down,
 * on which Windows shuts down as on a real machine, instead of switching the guest off at once. A guest closed by accident that way lost its
 * disks' clean state. Without the variable the button does what QEMU does; window-close=off still turns it off.
 */
static const char window_close_powerdown[] = "powerdown";

static int window_close_powers_down(void)
{
    static int wanted = -1;

    if (wanted < 0) {
        const char *value = getenv("FVM3DX_WINDOW_CLOSE");
        wanted = (value && strcmp(value, window_close_powerdown) == 0) ? 1 : 0;
    }
    return wanted;
}

static void window_close_request(void)
{
    if (window_close_powers_down()) {
        qemu_system_powerdown_request();
        return;
    }
    shutdown_action = SHUTDOWN_ACTION_POWEROFF;
    qemu_system_shutdown_request(SHUTDOWN_CAUSE_HOST_UI);
}

/* Set when the pointer left the window although we hold it, cleared when it comes back. */
static int grab_escaped;

/* The grab QEMU gave up when the window lost the focus, to be taken again when the focus comes back -- a game that changes its resolution makes
 * the window lose and regain the focus. */
static int grab_before_focus_loss;

/* fvm3dx: Ctrl+Alt+G let the mouse go in full screen. Until it is grabbed again on purpose, a tablet's motion or the window's focus does not grab it. */
static bool mouse_released_in_full_screen;

/* Puts a grab that QEMU holds into force again: switching it off and on is what Ctrl+Alt+G does by hand, and the only thing that works after SDL
 * dropped it unnoticed. Relative mode belongs to the window with keyboard focus. */
static void grab_reassert(struct sdl2_console *scon)
{
    if (!gui_grab || scon == NULL || scon->real_window == NULL) {
        return;
    }
    SDL_SetRelativeMouseMode(SDL_FALSE);
    SDL_SetWindowGrab(scon->real_window, SDL_FALSE);
    SDL_SetWindowGrab(scon->real_window, SDL_TRUE);
    if (relative_mouse_mode_applies(scon)) {
        SDL_SetRelativeMouseMode(SDL_TRUE);
    }
}

/* Makes SDL's grab and relative mode agree with gui_grab; idempotent, so every event that could have disturbed them may call it. Relative mode
 * left on without a grab looks like a hung pointer. */
static void grab_resync(struct sdl2_console *scon)
{
    if (scon == NULL || scon->real_window == NULL) {
        return;
    }
    SDL_bool sdl_holds = SDL_GetWindowGrab(scon->real_window);
    if (gui_grab && !sdl_holds) {
        SDL_SetWindowGrab(scon->real_window, SDL_TRUE);
    } else if (!gui_grab && sdl_holds) {
        SDL_SetWindowGrab(scon->real_window, SDL_FALSE);
    }
    SDL_bool relative_is_on = SDL_GetRelativeMouseMode();
    if (!gui_grab && relative_is_on) {
        SDL_SetRelativeMouseMode(SDL_FALSE);
    }
}
static bool guest_cursor;
static int guest_x, guest_y;
static SDL_Cursor *guest_sprite;
static Notifier mouse_mode_notifier;

#define SDL2_REFRESH_INTERVAL_BUSY 10
#define SDL2_MAX_IDLE_COUNT (2 * GUI_REFRESH_INTERVAL_DEFAULT \
                             / SDL2_REFRESH_INTERVAL_BUSY + 1)

/* introduced in SDL 2.0.10 */
#ifndef SDL_HINT_RENDER_BATCHING
#define SDL_HINT_RENDER_BATCHING "SDL_RENDER_BATCHING"
#endif

static void sdl_update_caption(struct sdl2_console *scon);

static struct sdl2_console *get_scon_from_window(uint32_t window_id)
{
    int i;
    SDL_Window *window = SDL_GetWindowFromID(window_id);
    /*
     * fvm3dx: an event without a window (window_id 0, which SDL sends for a grabbed mouse when no window has the focus) must not match a
     * console whose window is gone -- such as the fvm3dx device's own console while the device holds the VGA's. Its window size is 0 x 0,
     * and handle_mousemotion() divides by it.
     */
    if (window == NULL) {
        return NULL;
    }
    for (i = 0; i < sdl2_num_outputs; i++) {
        if (sdl2_console[i].real_window == window) {
            return &sdl2_console[i];
        }
    }
    return NULL;
}

/*
 * fvm3dx: the bars of fvm3dx View (ui/fvm3dx-view/). They take rows at the window's top and bottom and a thin frame at its sides, the picture gets the rest;
 * full screen has none. A window with them has no decoration of the window manager, their title bar stands in for it.
 * F11 hides and shows all but the title bar and does not reach the guest then. Over a bar the pointer is the host's, unless the guest holds a button.
 * They are drawn with OpenGL: a display without it has the window manager's decoration and no bars.
 */
typedef struct Sdl2Bars {
    int top;
    int bottom;
    int sides;
} Sdl2Bars;

/* The bars the window has when it is neither maximized nor in full screen. */
static Sdl2Bars sdl2_windowed_bars(struct sdl2_console *scon)
{
    Sdl2Bars bars = { 0 };
#ifdef CONFIG_OPENGL
    if (scon->view != NULL) {
        Fvm3dxViewBars view_bars = fvm3dx_view_windowed_bars(scon->view);
        bars.top = view_bars.top;
        bars.bottom = view_bars.bottom;
        bars.sides = view_bars.sides;
    }
#endif
    return bars;
}

static Sdl2Bars sdl2_shown_bars(struct sdl2_console *scon)
{
    Sdl2Bars bars = { 0 };
#ifdef CONFIG_OPENGL
    if (scon->view != NULL) {
        Fvm3dxViewBars view_bars = fvm3dx_view_shown_bars(scon->view);
        bars.top = view_bars.top;
        bars.bottom = view_bars.bottom;
        bars.sides = view_bars.sides;
    }
#endif
    return bars;
}

void sdl2_view_draw(struct sdl2_console *scon, int window_width, int window_height)
{
#ifdef CONFIG_OPENGL
    if (scon->view != NULL) {
        fvm3dx_view_draw(scon->view, window_width, window_height);
    }
#endif
}

bool sdl2_view_needs_draw(struct sdl2_console *scon)
{
    bool needs_draw = false;
#ifdef CONFIG_OPENGL
    needs_draw = scon->view != NULL && fvm3dx_view_needs_draw(scon->view);
#endif
    return needs_draw;
}

/* The pointer is over a bar, or its left button went down there and is still held. */
static bool pointer_in_bars;
static bool bars_hold_button;

static bool sdl2_point_in_bars(struct sdl2_console *scon, int window_x, int window_y)
{
    int window_width = 0;
    int window_height = 0;
    Sdl2Bars bars = sdl2_shown_bars(scon);
    SDL_GetWindowSize(scon->real_window, &window_width, &window_height);
    bool in_rows = window_y < bars.top || window_y >= window_height - bars.bottom;
    bool in_columns = window_x < bars.sides || window_x >= window_width - bars.sides;
    return in_rows || in_columns;
}

/*
 * fvm3dx: where QEMU's window stands and how large it gets.
 * FVM3DX_WINDOW_LIMIT=<10-100> makes the window, its frame included, at most that percentage of its monitor's usable area on each side, 75 without the variable; the usable area is the desktop without its panels.
 * A guest mode larger than that shrinks the window by one factor on both sides, and the picture scales into it (sdl2_picture_rectangle(), in 2D SDL_RenderSetLogicalSize()); a mode that fits keeps QEMU's own size, the guest's, Ctrl+Alt+0 included.
 * FVM3DX_WINDOW_POSITION=center, the default, puts the window in the middle of its monitor's usable area whenever QEMU gives it a size and when it leaves full screen.
 * FVM3DX_WINDOW_POSITION=wm leaves the place to SDL and the window manager and only moves a window back onto its monitor where it sticks out over the edge.
 * FVM3DX_MONITOR=<output>, such as DP-1, makes the window and the full screen appear on that monitor; without it SDL and the window manager pick one.
 * A size or place dragged by hand stays until QEMU sizes the window again; full screen and a maximized window are left alone.
 */

#define SDL2_WINDOW_DISPLAY_UNCHOSEN (-1)

static const int window_limit_default_percent = 75;
static const int window_limit_lowest_percent = 10;
static const int window_limit_highest_percent = 100;
static const char window_position_center[] = "center";
static const char window_position_window_manager[] = "wm";

/* The frame the window manager draws around the window's inside. */
typedef struct Sdl2WindowFrame {
    int top;
    int left;
    int bottom;
    int right;
} Sdl2WindowFrame;

/* Where the inside of a window may stand on a display, its frame around it, and the largest inside the limit allows there. */
typedef struct Sdl2WindowSpace {
    SDL_Rect area;
    int largest_width;
    int largest_height;
} Sdl2WindowSpace;

/* FVM3DX_WINDOW_LIMIT: the percentage of its monitor's usable area the window may cover on each side. */
static int sdl2_window_limit_percent(void)
{
    static bool looked_up;
    static int limit_percent;

    if (looked_up) {
        return limit_percent;
    }
    looked_up = true;
    limit_percent = window_limit_default_percent;
    const char *value = getenv("FVM3DX_WINDOW_LIMIT");
    if (!value || !*value) {
        return limit_percent;
    }
    const int decimal_base = 10;
    int parsed_percent = 0;
    int parse_result = qemu_strtoi(value, NULL, decimal_base, &parsed_percent);
    bool in_range = parsed_percent >= window_limit_lowest_percent && parsed_percent <= window_limit_highest_percent;
    if (parse_result != 0 || !in_range) {
        warn_report("fvm3dx: FVM3DX_WINDOW_LIMIT=%s is no percentage from %d to %d, the window may cover %d %% of its monitor", value, window_limit_lowest_percent, window_limit_highest_percent, limit_percent);
        return limit_percent;
    }
    limit_percent = parsed_percent;
    return limit_percent;
}

/* FVM3DX_WINDOW_POSITION: true where QEMU puts the window in the middle of its monitor, false where SDL and the window manager place it. */
static bool sdl2_window_centered(void)
{
    static bool looked_up;
    static bool centered;

    if (looked_up) {
        return centered;
    }
    looked_up = true;
    centered = true;
    const char *value = getenv("FVM3DX_WINDOW_POSITION");
    if (!value || !*value || strcmp(value, window_position_center) == 0) {
        return centered;
    }
    if (strcmp(value, window_position_window_manager) == 0) {
        centered = false;
        return centered;
    }
    warn_report("fvm3dx: FVM3DX_WINDOW_POSITION=%s is neither %s nor %s, the window is centered", value, window_position_center, window_position_window_manager);
    return centered;
}

/* FVM3DX_MONITOR: the SDL display the window appears on, SDL2_WINDOW_DISPLAY_UNCHOSEN where SDL and the window manager pick one. */
static int sdl2_window_chosen_display(void)
{
    static bool looked_up;
    static int chosen_display;

    if (looked_up) {
        return chosen_display;
    }
    looked_up = true;
    chosen_display = SDL2_WINDOW_DISPLAY_UNCHOSEN;
    const char *output = getenv("FVM3DX_MONITOR");
    if (!output || !*output) {
        return chosen_display;
    }
    /* SDL names a display by its output and its size, such as DP-1 27". */
    const char output_name_end = ' ';
    size_t output_length = strlen(output);
    int display_count = SDL_GetNumVideoDisplays();
    for (int display_index = 0; display_index < display_count; display_index++) {
        const char *display_name = SDL_GetDisplayName(display_index);
        if (!display_name) {
            continue;
        }
        bool same_start = strncmp(display_name, output, output_length) == 0;
        if (!same_start) {
            continue;
        }
        char after_output = display_name[output_length];
        bool same_output = after_output == '\0' || after_output == output_name_end;
        if (same_output) {
            chosen_display = display_index;
            return chosen_display;
        }
    }
    warn_report("fvm3dx: FVM3DX_MONITOR=%s names no monitor SDL knows, SDL and the window manager pick one", output);
    return chosen_display;
}

/* The space a window's inside has in a display's usable area, its frame around it; false if SDL knows no such display. */
static bool sdl2_display_window_space(int display_index, const Sdl2WindowFrame *frame, Sdl2WindowSpace *space)
{
    SDL_Rect usable;
    if (display_index < 0) {
        return false;
    }
    int usable_result = SDL_GetDisplayUsableBounds(display_index, &usable);
    if (usable_result != 0) {
        return false;
    }
    int frame_width = frame->left + frame->right;
    int frame_height = frame->top + frame->bottom;
    space->area.x = usable.x + frame->left;
    space->area.y = usable.y + frame->top;
    space->area.w = usable.w - frame_width;
    space->area.h = usable.h - frame_height;
    const int whole_percent = 100;
    int limit_percent = sdl2_window_limit_percent();
    int limited_outer_width = usable.w * limit_percent / whole_percent;
    int limited_outer_height = usable.h * limit_percent / whole_percent;
    space->largest_width = limited_outer_width - frame_width;
    space->largest_height = limited_outer_height - frame_height;
    bool has_room = space->area.w > 0 && space->area.h > 0 && space->largest_width > 0 && space->largest_height > 0;
    return has_room;
}

/* The space of the monitor the window stands on, with the frame the window manager has drawn around it; false if SDL cannot tell. */
static bool sdl2_window_space(SDL_Window *window, Sdl2WindowSpace *space)
{
    /* Where SDL cannot tell the frame -- no window manager, full screen --, it reports none. */
    Sdl2WindowFrame frame = { 0 };
    SDL_GetWindowBordersSize(window, &frame.top, &frame.left, &frame.bottom, &frame.right);
    int display_index = SDL_GetWindowDisplayIndex(window);
    bool space_known = sdl2_display_window_space(display_index, &frame, space);
    return space_known;
}

/* The size of the picture where it and the bars fit into the limit, else the largest size of the picture's shape that does; the bars come on top of it. */
static void sdl2_window_size_within(const Sdl2WindowSpace *space, int picture_width, int picture_height, const Sdl2Bars *bars, int *window_width, int *window_height)
{
    const int smallest_side = 1;
    const int side_count = 2;
    int bars_width = bars->sides * side_count;
    int bars_height = bars->top + bars->bottom;
    int largest_picture_width = MAX(space->largest_width - bars_width, smallest_side);
    int largest_picture_height = MAX(space->largest_height - bars_height, smallest_side);
    *window_width = picture_width + bars_width;
    *window_height = picture_height + bars_height;
    bool sized = picture_width > 0 && picture_height > 0;
    bool fits = picture_width <= largest_picture_width && picture_height <= largest_picture_height;
    if (!sized || fits) {
        return;
    }
    /* One factor for both sides, the smaller of the two the limit allows; the fractions are compared crosswise. */
    int64_t width_allows = (int64_t)largest_picture_width * picture_height;
    int64_t height_allows = (int64_t)largest_picture_height * picture_width;
    if (width_allows <= height_allows) {
        *window_width = largest_picture_width;
        *window_height = (int64_t)picture_height * largest_picture_width / picture_width;
    } else {
        *window_width = (int64_t)picture_width * largest_picture_height / picture_height;
        *window_height = largest_picture_height;
    }
    *window_width = MAX(*window_width, smallest_side) + bars_width;
    *window_height = MAX(*window_height, smallest_side) + bars_height;
}

/* Puts a window of this size in the middle of the space, or, where the window manager places it, moves it back onto the space where it sticks out. */
static void sdl2_window_place(SDL_Window *window, const Sdl2WindowSpace *space, int window_width, int window_height)
{
    int window_x = 0;
    int window_y = 0;
    SDL_GetWindowPosition(window, &window_x, &window_y);
    int placed_x = 0;
    int placed_y = 0;
    bool centered = sdl2_window_centered();
    if (centered) {
        const int halves = 2;
        placed_x = space->area.x + (space->area.w - window_width) / halves;
        placed_y = space->area.y + (space->area.h - window_height) / halves;
    } else {
        int rightmost_x = space->area.x + space->area.w - window_width;
        int lowest_y = space->area.y + space->area.h - window_height;
        placed_x = MAX(MIN(window_x, rightmost_x), space->area.x);
        placed_y = MAX(MIN(window_y, lowest_y), space->area.y);
    }
    bool moved = placed_x != window_x || placed_y != window_y;
    if (moved) {
        SDL_SetWindowPosition(window, placed_x, placed_y);
    }
}

/* Gives the window the picture's size, no larger than the limit on the monitor it stands on, and places it there. */
static void sdl2_window_fit_display(struct sdl2_console *scon, int picture_width, int picture_height)
{
    SDL_Window *window = scon->real_window;
    Sdl2Bars bars = sdl2_windowed_bars(scon);
    const int side_count = 2;
    Sdl2WindowSpace space;
    bool space_known = sdl2_window_space(window, &space);
    if (!space_known) {
        SDL_SetWindowSize(window, picture_width + bars.sides * side_count, picture_height + bars.top + bars.bottom);
        return;
    }
    int window_width = 0;
    int window_height = 0;
    sdl2_window_size_within(&space, picture_width, picture_height, &bars, &window_width, &window_height);
    SDL_SetWindowSize(window, window_width, window_height);

    /* SDL and the window manager place a full screen or maximized window themselves; the size above is the one it comes back to. */
    Uint32 window_flags = SDL_GetWindowFlags(window);
    const Uint32 placed_elsewhere = SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MAXIMIZED;
    if (gui_fullscreen || (window_flags & placed_elsewhere) != 0) {
        return;
    }
    sdl2_window_place(window, &space, window_width, window_height);
}

/*
 * Puts a window that has just left full screen in the middle of its monitor, at the size it came back with; where the window manager places it, nothing.
 * Right after SDL_SetWindowFullscreen() SDL knows the window's size and frame, and a place set then holds.
 * Without it KWin moved a window that had grown in full screen into the monitor's corner.
 */
static void sdl2_window_place_after_full_screen(struct sdl2_console *scon)
{
    bool centered = sdl2_window_centered();
    if (!centered) {
        return;
    }
    SDL_Window *window = scon->real_window;
    Uint32 window_flags = SDL_GetWindowFlags(window);
    const Uint32 placed_elsewhere = SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MAXIMIZED;
    if ((window_flags & placed_elsewhere) != 0) {
        return;
    }
    Sdl2WindowSpace space;
    bool space_known = sdl2_window_space(window, &space);
    if (!space_known) {
        return;
    }
    int window_width = 0;
    int window_height = 0;
    SDL_GetWindowSize(window, &window_width, &window_height);
    sdl2_window_place(window, &space, window_width, window_height);
}

#ifdef CONFIG_OPENGL
static Fvm3dxViewZone sdl2_view_zone_at(struct sdl2_console *scon, int window_x, int window_y)
{
    int window_width = 0;
    int window_height = 0;
    SDL_GetWindowSize(scon->real_window, &window_width, &window_height);
    Fvm3dxViewZone zone = fvm3dx_view_zone_at(scon->view, window_x, window_y, window_width, window_height);
    return zone;
}

static bool sdl2_guest_holds_mouse(struct sdl2_console *scon);

/* fvm3dx: SDL asks what a place of the window is; the window manager then moves or resizes the window, as with its own decoration. */
static SDL_HitTestResult sdl2_view_hit_test(SDL_Window *window, const SDL_Point *point, void *data)
{
    static const SDL_HitTestResult results[] = {
        [FVM3DX_VIEW_ZONE_CONTENT] = SDL_HITTEST_NORMAL,
        [FVM3DX_VIEW_ZONE_MOVE] = SDL_HITTEST_DRAGGABLE,
        [FVM3DX_VIEW_ZONE_TOP_LEFT] = SDL_HITTEST_RESIZE_TOPLEFT,
        [FVM3DX_VIEW_ZONE_TOP] = SDL_HITTEST_RESIZE_TOP,
        [FVM3DX_VIEW_ZONE_TOP_RIGHT] = SDL_HITTEST_RESIZE_TOPRIGHT,
        [FVM3DX_VIEW_ZONE_RIGHT] = SDL_HITTEST_RESIZE_RIGHT,
        [FVM3DX_VIEW_ZONE_BOTTOM_RIGHT] = SDL_HITTEST_RESIZE_BOTTOMRIGHT,
        [FVM3DX_VIEW_ZONE_BOTTOM] = SDL_HITTEST_RESIZE_BOTTOM,
        [FVM3DX_VIEW_ZONE_BOTTOM_LEFT] = SDL_HITTEST_RESIZE_BOTTOMLEFT,
        [FVM3DX_VIEW_ZONE_LEFT] = SDL_HITTEST_RESIZE_LEFT,
    };
    struct sdl2_console *scon = data;
    bool guest_holds_mouse = sdl2_guest_holds_mouse(scon);
    if (scon->view == NULL || gui_fullscreen || guest_holds_mouse) {
        return SDL_HITTEST_NORMAL;
    }
    Fvm3dxViewZone zone = sdl2_view_zone_at(scon, point->x, point->y);
    return results[zone];
}

/* Tells the bars how the window stands. */
static void sdl2_view_read_window(struct sdl2_console *scon)
{
    if (scon->view == NULL || scon->real_window == NULL) {
        return;
    }
    Uint32 window_flags = SDL_GetWindowFlags(scon->real_window);
    bool is_maximized = (window_flags & SDL_WINDOW_MAXIMIZED) != 0;
    bool has_focus = (window_flags & SDL_WINDOW_INPUT_FOCUS) != 0;
    fvm3dx_view_set_window_state(scon->view, is_maximized, has_focus);
}

/* On Windows the window has the icon of the program, which holds it in every size. */
static void sdl2_view_set_icon(struct sdl2_console *scon)
{
#ifndef _WIN32
    const int bits_per_pixel = 32;
    const int bytes_per_pixel = 4;
    int width = 0;
    int height = 0;
    unsigned char *pixels = fvm3dx_view_load_icon(&width, &height);
    if (pixels == NULL) {
        return;
    }
    SDL_Surface *icon = SDL_CreateRGBSurfaceWithFormatFrom(pixels, width, height, bits_per_pixel, width * bytes_per_pixel, SDL_PIXELFORMAT_RGBA32);
    if (icon != NULL) {
        SDL_SetWindowIcon(scon->real_window, icon);
        SDL_FreeSurface(icon);
    }
    fvm3dx_view_free_icon(pixels);
#endif
}

static void sdl2_view_attach_window(struct sdl2_console *scon)
{
    /* Room for the caption buttons and the first menus. */
    const int smallest_window_width = 320;
    const int smallest_window_height = 240;
    if (scon->view == NULL) {
        return;
    }
    SDL_SetWindowMinimumSize(scon->real_window, smallest_window_width, smallest_window_height);
    SDL_SetWindowHitTest(scon->real_window, sdl2_view_hit_test, scon);
    sdl2_view_set_icon(scon);
    sdl2_view_read_window(scon);
}

static void sdl2_toggle_maximized(struct sdl2_console *scon)
{
    Uint32 window_flags = SDL_GetWindowFlags(scon->real_window);
    bool is_maximized = (window_flags & SDL_WINDOW_MAXIMIZED) != 0;
    if (is_maximized) {
        SDL_RestoreWindow(scon->real_window);
    } else {
        SDL_MaximizeWindow(scon->real_window);
    }
}
#endif

void sdl2_window_create(struct sdl2_console *scon)
{
    int flags = 0;

    if (!scon->surface) {
        return;
    }
    assert(!scon->real_window);

    if (gui_fullscreen) {
        flags |= SDL_WINDOW_FULLSCREEN_DESKTOP;
    } else {
        flags |= SDL_WINDOW_RESIZABLE;
    }
    if (scon->hidden) {
        flags |= SDL_WINDOW_HIDDEN;
    }
#ifdef CONFIG_OPENGL
    if (scon->opengl) {
        flags |= SDL_WINDOW_OPENGL;
    }
    /* fvm3dx: the bars bring a title bar and a frame of their own. One that starts in full screen can be resized once it leaves it. */
    if (scon->view != NULL) {
        flags |= SDL_WINDOW_BORDERLESS | SDL_WINDOW_RESIZABLE;
    }
#endif

    /*
     * fvm3dx: on the chosen monitor, no larger than the limit (sdl2_window_fit_display()).
     * Before the window exists its frame is unknown, and without a chosen monitor so is its monitor, taken as the first; the fit below takes both as they turned out.
     */
    int picture_width = surface_width(scon->surface);
    int picture_height = surface_height(scon->surface);
    Sdl2Bars bars = sdl2_windowed_bars(scon);
    const int side_count = 2;
    int window_width = picture_width + bars.sides * side_count;
    int window_height = picture_height + bars.top + bars.bottom;
    int chosen_display = sdl2_window_chosen_display();
    bool display_chosen = chosen_display != SDL2_WINDOW_DISPLAY_UNCHOSEN;
    const int first_display = 0;
    int expected_display = display_chosen ? chosen_display : first_display;
    const Sdl2WindowFrame frame_unknown = { 0 };
    Sdl2WindowSpace expected_space;
    bool expected_space_known = sdl2_display_window_space(expected_display, &frame_unknown, &expected_space);
    if (expected_space_known) {
        sdl2_window_size_within(&expected_space, picture_width, picture_height, &bars, &window_width, &window_height);
    }
    int window_position = SDL_WINDOWPOS_UNDEFINED;
    bool centered = sdl2_window_centered();
    if (display_chosen && centered) {
        window_position = SDL_WINDOWPOS_CENTERED_DISPLAY(chosen_display);
    } else if (display_chosen) {
        window_position = SDL_WINDOWPOS_UNDEFINED_DISPLAY(chosen_display);
    }
    scon->real_window = SDL_CreateWindow("", window_position, window_position, window_width, window_height, flags);
#ifdef CONFIG_OPENGL
    sdl2_view_attach_window(scon);
#endif
    sdl2_window_fit_display(scon, picture_width, picture_height);
    if (scon->opengl) {
        const char *driver = "opengl";

        if (scon->opts->gl == DISPLAY_GL_MODE_ES) {
            driver = "opengles2";
            SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK,
                                SDL_GL_CONTEXT_PROFILE_ES);
        }

        SDL_SetHint(SDL_HINT_RENDER_DRIVER, driver);
        SDL_SetHint(SDL_HINT_RENDER_BATCHING, "1");

        scon->winctx = SDL_GL_CreateContext(scon->real_window);
#ifdef WIN32
        /* fvm3dx: a full-screen window of OpenGL goes to the screen past the desktop's compositor, which would keep its pictures whole. */
        SDL_GL_SetSwapInterval(1);
#else
        SDL_GL_SetSwapInterval(0);
#endif

        /* fvm3dx: SDL uses WGL on Windows, and asking for EGL there ends QEMU when no EGL library is found. */
#if defined(CONFIG_OPENGL) && !defined(WIN32)
        qemu_egl_display = eglGetCurrentDisplay();
#endif
    } else {
        /* The SDL renderer is only used by sdl2-2D, when OpenGL is disabled */
        scon->real_renderer = SDL_CreateRenderer(scon->real_window, -1, 0);
    }

    sdl_update_caption(scon);
}

void sdl2_window_destroy(struct sdl2_console *scon)
{
    if (!scon->real_window) {
        return;
    }

    if (scon->winctx) {
#ifdef WIN32
        /* fvm3dx: not under the hands of the thread that swaps. */
        sdl2_gl_acquire(scon);
        scon->late_dmabuf = NULL;
        scon->late_flush = false;
#endif
#ifdef CONFIG_OPENGL
        if (scon->view != NULL) {
            sdl2_gl_acquire(scon);
            fvm3dx_view_release_graphics(scon->view);
        }
#endif
        SDL_GL_DeleteContext(scon->winctx);
        scon->winctx = NULL;
    }
    if (scon->real_renderer) {
        SDL_DestroyRenderer(scon->real_renderer);
        scon->real_renderer = NULL;
    }
    SDL_DestroyWindow(scon->real_window);
    scon->real_window = NULL;
}

void sdl2_window_resize(struct sdl2_console *scon)
{
    if (!scon->real_window) {
        return;
    }

    /* fvm3dx: no larger than the limit, and placed (sdl2_window_fit_display()). */
    int picture_width = surface_width(scon->surface);
    int picture_height = surface_height(scon->surface);
    sdl2_window_fit_display(scon, picture_width, picture_height);
}

#ifdef CONFIG_OPENGL
/* F11: the window grows or shrinks by the bars, the picture keeps its size; in a maximized window the picture takes or gives the rows. */
static void sdl2_toggle_bars(struct sdl2_console *scon)
{
    int window_width = 0;
    int window_height = 0;
    SDL_GetWindowSize(scon->real_window, &window_width, &window_height);
    Sdl2Bars bars_before = sdl2_windowed_bars(scon);
    fvm3dx_view_toggle_bars(scon->view);
    Sdl2Bars bars_after = sdl2_windowed_bars(scon);
    Uint32 window_flags = SDL_GetWindowFlags(scon->real_window);
    if ((window_flags & SDL_WINDOW_MAXIMIZED) != 0) {
        return;
    }
    int height_change = bars_after.top + bars_after.bottom - bars_before.top - bars_before.bottom;
    SDL_SetWindowSize(scon->real_window, window_width, window_height + height_change);
}
#endif

/*
 * fvm3dx: the picture keeps its aspect ratio or fills the window, as the console's scaling says; without one, QEMU's own way. A zoom part of the
 * scanout fills the window either way. Drawing (sdl2-gl.c) and the absolute pointer (sdl2_window_point_to_surface()) both go through this
 * rectangle. The 2D renderer always fills the window.
 */
static void sdl2_picture_rectangle_within(struct sdl2_console *scon, int window_width, int window_height, SDL_Rect *rectangle)
{
    rectangle->x = 0;
    rectangle->y = 0;
    rectangle->w = window_width;
    rectangle->h = window_height;
#ifdef CONFIG_OPENGL
    if (!scon->opengl) {
        return;
    }
    int picture_width = 0;
    int picture_height = 0;
    if (scon->scanout_mode) {
        picture_width = scon->guest_fb.width;
        picture_height = scon->guest_fb.height;
    } else if (scon->surface != NULL) {
        picture_width = surface_width(scon->surface);
        picture_height = surface_height(scon->surface);
    }
    QemuConsoleScaling scaling = qemu_console_get_scaling(scon->dcl.con);
    if (scaling == QEMU_CONSOLE_SCALING_UNSET) {
        /* QEMU's own way: a surface keeps its aspect ratio (surface_gl_setup_viewport()), a scanout fills the window (egl_fb_blit()). */
        scaling = scon->scanout_mode ? QEMU_CONSOLE_SCALING_STRETCH : QEMU_CONSOLE_SCALING_ASPECT;
    }
    bool sized = picture_width > 0 && picture_height > 0 && window_width > 0 && window_height > 0;
    if (!sized) {
        return;
    }
    /*
     * A zoom fills the window with a part of the scanout (qemu_console_get_zoom()): the whole picture is drawn so large that the part lands there,
     * the rest lies outside the window. Keeping the part's aspect ratio, the scale is the window's side over the part's, as a fraction; stretched,
     * each direction has its own.
     */
    int zoom_x = 0;
    int zoom_y = 0;
    int zoom_width = 0;
    int zoom_height = 0;
    bool zoomed = scon->scanout_mode && qemu_console_get_zoom(scon->dcl.con, &zoom_x, &zoom_y, &zoom_width, &zoom_height);
    bool keeps_aspect = scaling == QEMU_CONSOLE_SCALING_ASPECT;
    if (zoomed && !keeps_aspect) {
        int64_t stretched_left = (int64_t)zoom_x * window_width / zoom_width;
        int64_t stretched_top = (int64_t)zoom_y * window_height / zoom_height;
        rectangle->x = -stretched_left;
        rectangle->y = -stretched_top;
        rectangle->w = (int64_t)picture_width * window_width / zoom_width;
        rectangle->h = (int64_t)picture_height * window_height / zoom_height;
        return;
    }
    if (!keeps_aspect) {
        return;
    }
    /* The space the picture leaves goes to two bars of the same size. */
    const int bar_count = 2;
    if (zoomed) {
        int64_t window_cross_zoom = (int64_t)window_width * zoom_height;
        int64_t zoom_cross_window = (int64_t)zoom_width * window_height;
        bool width_limits = window_cross_zoom <= zoom_cross_window;
        int64_t scale_numerator = width_limits ? window_width : window_height;
        int64_t scale_denominator = width_limits ? zoom_width : zoom_height;
        int64_t shown_width = (int64_t)zoom_width * scale_numerator / scale_denominator;
        int64_t shown_height = (int64_t)zoom_height * scale_numerator / scale_denominator;
        int64_t shown_left = (window_width - shown_width) / bar_count;
        int64_t shown_top = (window_height - shown_height) / bar_count;
        int64_t zoom_left_scaled = (int64_t)zoom_x * scale_numerator / scale_denominator;
        int64_t zoom_top_scaled = (int64_t)zoom_y * scale_numerator / scale_denominator;
        rectangle->x = shown_left - zoom_left_scaled;
        rectangle->y = shown_top - zoom_top_scaled;
        rectangle->w = (int64_t)picture_width * scale_numerator / scale_denominator;
        rectangle->h = (int64_t)picture_height * scale_numerator / scale_denominator;
        return;
    }
    int64_t window_cross = (int64_t)window_width * picture_height;
    int64_t picture_cross = (int64_t)picture_width * window_height;
    if (window_cross > picture_cross) {
        /* Wider than the picture: bars left and right. */
        rectangle->w = picture_cross / picture_height;
        rectangle->x = (window_width - rectangle->w) / bar_count;
    } else if (window_cross < picture_cross) {
        /* Taller than the picture: bars above and below. */
        rectangle->h = window_cross / picture_width;
        rectangle->y = (window_height - rectangle->h) / bar_count;
    }
#endif
}

/* The same in the room the bars leave. */
void sdl2_picture_rectangle(struct sdl2_console *scon, int window_width, int window_height, SDL_Rect *rectangle)
{
    const int smallest_side = 1;
    const int side_count = 2;
    Sdl2Bars bars = sdl2_shown_bars(scon);
    int width_between = MAX(window_width - bars.sides * side_count, smallest_side);
    int height_between = MAX(window_height - bars.top - bars.bottom, smallest_side);
    sdl2_picture_rectangle_within(scon, width_between, height_between, rectangle);
    rectangle->x += bars.sides;
    rectangle->y += bars.top;
}

/* fvm3dx: a pointer position in the window, in the coordinates of the console's surface; over a bar it is held at the picture's edge. */
static void sdl2_window_point_to_surface(struct sdl2_console *scon, int window_x, int window_y, int *surface_x, int *surface_y)
{
    int window_width = 0;
    int window_height = 0;
    SDL_GetWindowSize(scon->real_window, &window_width, &window_height);
    SDL_Rect picture;
    sdl2_picture_rectangle(scon, window_width, window_height, &picture);
    if (picture.w <= 0 || picture.h <= 0) {
        *surface_x = 0;
        *surface_y = 0;
        return;
    }
    int inside_x = MIN(MAX(window_x - picture.x, 0), picture.w - 1);
    int inside_y = MIN(MAX(window_y - picture.y, 0), picture.h - 1);
    int surface_w = surface_width(scon->surface);
    int surface_h = surface_height(scon->surface);
    *surface_x = (int64_t)inside_x * surface_w / picture.w;
    *surface_y = (int64_t)inside_y * surface_h / picture.h;
}

static void sdl2_redraw(struct sdl2_console *scon)
{
    if (scon->opengl) {
#ifdef CONFIG_OPENGL
        sdl2_gl_redraw(scon);
#endif
    } else {
        sdl2_2d_redraw(scon);
    }
}

static void sdl_update_caption(struct sdl2_console *scon)
{
    char win_title[1024];
    char icon_title[1024];
    const char *status = "";

    if (!runstate_is_running()) {
        status = " [Stopped]";
    } else if (gui_grab) {
        if (alt_grab) {
#ifdef CONFIG_DARWIN
            status = " - Press ⌃⌥⇧G to exit grab";
#else
            status = " - Press Ctrl-Alt-Shift-G to exit grab";
#endif
        } else if (ctrl_grab) {
            status = " - Press Right-Ctrl-G to exit grab";
        } else {
#ifdef CONFIG_DARWIN
            status = " - Press ⌃⌥G to exit grab";
#else
            status = " - Press Ctrl-Alt-G to exit grab";
#endif
        }
    }

    if (qemu_name) {
        snprintf(win_title, sizeof(win_title), "QEMU (%s-%d)%s", qemu_name,
                 scon->idx, status);
        snprintf(icon_title, sizeof(icon_title), "QEMU (%s)", qemu_name);
    } else {
        snprintf(win_title, sizeof(win_title), "QEMU%s", status);
        snprintf(icon_title, sizeof(icon_title), "QEMU");
    }

#ifdef CONFIG_OPENGL
    if (scon->real_window && scon->view != NULL) {
        g_autofree char *view_title = fvm3dx_view_window_title(scon->view);
        SDL_SetWindowTitle(scon->real_window, view_title);
        return;
    }
#endif
    if (scon->real_window) {
        SDL_SetWindowTitle(scon->real_window, win_title);
    }
}

static void sdl_hide_cursor(struct sdl2_console *scon)
{
    if (scon->opts->has_show_cursor && scon->opts->show_cursor) {
        return;
    }

    SDL_ShowCursor(SDL_DISABLE);
    SDL_SetCursor(sdl_cursor_hidden);

    if (!qemu_input_is_absolute(scon->dcl.con)) {
        SDL_SetRelativeMouseMode(SDL_TRUE);
    }
}

static void sdl_show_cursor(struct sdl2_console *scon)
{
    if (scon->opts->has_show_cursor && scon->opts->show_cursor) {
        return;
    }

    if (!qemu_input_is_absolute(scon->dcl.con)) {
        SDL_SetRelativeMouseMode(SDL_FALSE);
    }

    if (guest_cursor && !pointer_in_bars &&
        (gui_grab || qemu_input_is_absolute(scon->dcl.con) || absolute_enabled)) {
        SDL_SetCursor(guest_sprite);
    } else {
        SDL_SetCursor(sdl_cursor_normal);
    }

    SDL_ShowCursor(SDL_ENABLE);
}

static void sdl_grab_start(struct sdl2_console *scon)
{
    QemuConsole *con = scon ? scon->dcl.con : NULL;

    if (!con || !qemu_console_is_graphic(con)) {
        return;
    }
    /*
     * If the application is not active, do not try to enter grab state. This
     * prevents 'SDL_WM_GrabInput(SDL_GRAB_ON)' from blocking all the
     * application (SDL bug).
     */
    if (!(SDL_GetWindowFlags(scon->real_window) & SDL_WINDOW_INPUT_FOCUS)) {
        return;
    }
    if (guest_cursor) {
        SDL_SetCursor(guest_sprite);
        if (!qemu_input_is_absolute(scon->dcl.con) && !absolute_enabled) {
            SDL_WarpMouseInWindow(scon->real_window, guest_x, guest_y);
        }
    } else {
        sdl_hide_cursor(scon);
    }
    SDL_SetWindowGrab(scon->real_window, SDL_TRUE);
    if (relative_mouse_mode_applies(scon)) {
        SDL_SetRelativeMouseMode(SDL_TRUE);
    }
    gui_grab = 1;
    mouse_released_in_full_screen = false;
    sdl_update_caption(scon);
}

static void sdl_grab_end(struct sdl2_console *scon)
{
    if (relative_mouse_mode_wanted()) {
        SDL_SetRelativeMouseMode(SDL_FALSE);
    }
    SDL_SetWindowGrab(scon->real_window, SDL_FALSE);
    gui_grab = 0;
    sdl_show_cursor(scon);
    sdl_update_caption(scon);
}

static void absolute_mouse_grab(struct sdl2_console *scon)
{
    int mouse_x, mouse_y;
    int scr_w, scr_h;
    if (mouse_released_in_full_screen) {
        return;
    }
    SDL_GetMouseState(&mouse_x, &mouse_y);
    SDL_GetWindowSize(scon->real_window, &scr_w, &scr_h);
    if (sdl2_point_in_bars(scon, mouse_x, mouse_y)) {
        return;
    }
    if (mouse_x > 0 && mouse_x < scr_w - 1 &&
        mouse_y > 0 && mouse_y < scr_h - 1) {
        sdl_grab_start(scon);
    }
}

static void sdl_mouse_mode_change(Notifier *notify, void *data)
{
    if (qemu_input_is_absolute(sdl2_console[0].dcl.con)) {
        if (!absolute_enabled) {
            absolute_enabled = 1;
            SDL_SetRelativeMouseMode(SDL_FALSE);
            absolute_mouse_grab(&sdl2_console[0]);
        }
    } else if (absolute_enabled) {
        if (!gui_fullscreen) {
            sdl_grab_end(&sdl2_console[0]);
        }
        absolute_enabled = 0;
    }
}

/* fvm3dx: the buttons the guest believes are held live out here, so that sdl_release_guest_input() can let go of them. */
static uint32_t mouse_button_map[INPUT_BUTTON__MAX] = {
    [INPUT_BUTTON_LEFT]       = SDL_BUTTON(SDL_BUTTON_LEFT),
    [INPUT_BUTTON_MIDDLE]     = SDL_BUTTON(SDL_BUTTON_MIDDLE),
    [INPUT_BUTTON_RIGHT]      = SDL_BUTTON(SDL_BUTTON_RIGHT),
    [INPUT_BUTTON_SIDE]       = SDL_BUTTON(SDL_BUTTON_X1),
    [INPUT_BUTTON_EXTRA]      = SDL_BUTTON(SDL_BUTTON_X2)
};
static uint32_t mouse_button_state;

/* fvm3dx: a key or button let go after the window lost the focus is released where the guest never hears of it, and the guest holds it for good.
 * So everything held is let go when the focus goes, the way the GTK front end does it. */
static void sdl_release_guest_input(struct sdl2_console *scon)
{
    qkbd_state_lift_all_keys(scon->kbd);
    if (mouse_button_state != 0) {
        const uint32_t no_buttons = 0;
        qemu_input_update_buttons(scon->dcl.con, mouse_button_map, mouse_button_state, no_buttons);
        qemu_input_event_sync();
        mouse_button_state = no_buttons;
    }
}

#ifdef CONFIG_OPENGL
/* A menu or question that opened takes the keyboard too: the guest lets go of the keys it holds. */
static void sdl2_bars_hold_input(struct sdl2_console *scon)
{
    if (fvm3dx_view_holds_input(scon->view)) {
        sdl_release_guest_input(scon);
    }
}
#endif

static bool sdl2_guest_holds_mouse(struct sdl2_console *scon)
{
    bool pointer_is_absolute = qemu_input_is_absolute(scon->dcl.con) || absolute_enabled;
    bool holds_mouse = mouse_button_state != 0 || (gui_grab && !pointer_is_absolute);
    return holds_mouse;
}

/*
 * fvm3dx: gives the bars what the mouse does over them; true where the guest hears nothing of it.
 * The guest keeps the mouse while it holds a button or has it grabbed as a relative one, and a press that began in a bar stays there until the release.
 * An open menu or question of the bars has the mouse everywhere.
 */
static bool sdl2_bars_take_mouse(struct sdl2_console *scon, int window_x, int window_y, bool left_changed, bool left_is_down)
{
#ifdef CONFIG_OPENGL
    if (scon->view == NULL || gui_fullscreen) {
        return false;
    }
    bool pointer_is_absolute = qemu_input_is_absolute(scon->dcl.con) || absolute_enabled;
    bool guest_holds_mouse = sdl2_guest_holds_mouse(scon);
    bool bars_hold_input = bars_hold_button || fvm3dx_view_holds_input(scon->view);
    bool in_bars = !guest_holds_mouse && (bars_hold_input || sdl2_point_in_bars(scon, window_x, window_y));
    if (left_changed) {
        bars_hold_button = in_bars && left_is_down;
    }
    if (in_bars != pointer_in_bars) {
        pointer_in_bars = in_bars;
        if (in_bars && gui_grab) {
            sdl_grab_end(scon);
        } else if (pointer_is_absolute) {
            sdl_show_cursor(scon);
        }
    }
    if (!in_bars) {
        fvm3dx_view_pointer_left(scon->view);
        return false;
    }
    fvm3dx_view_pointer(scon->view, window_x, window_y);
    if (left_changed) {
        fvm3dx_view_left_button(scon->view, left_is_down);
        sdl2_bars_hold_input(scon);
    }
    return true;
#else
    return false;
#endif
}

static void sdl_send_mouse_event(struct sdl2_console *scon, int dx, int dy,
                                 int x, int y, int state)
{
    if (mouse_button_state != state) {
        qemu_input_update_buttons(scon->dcl.con, mouse_button_map, mouse_button_state, state);
        mouse_button_state = state;
    }

    if (qemu_input_is_absolute(scon->dcl.con)) {
        qemu_input_queue_abs(scon->dcl.con, INPUT_AXIS_X,
                             x, 0, surface_width(scon->surface));
        qemu_input_queue_abs(scon->dcl.con, INPUT_AXIS_Y,
                             y, 0, surface_height(scon->surface));
    } else {
        if (guest_cursor) {
            x -= guest_x;
            y -= guest_y;
            guest_x += x;
            guest_y += y;
            dx = x;
            dy = y;
        }
        qemu_input_queue_rel(scon->dcl.con, INPUT_AXIS_X, dx);
        qemu_input_queue_rel(scon->dcl.con, INPUT_AXIS_Y, dy);
    }
    qemu_input_event_sync();
}

/* fvm3dx: full screen has no status bar that says how the mouse gets back in. */
static void sdl2_notice_mouse_release(struct sdl2_console *scon)
{
#ifdef CONFIG_OPENGL
    if (scon->view == NULL || !gui_fullscreen) {
        return;
    }
    bool pointer_is_absolute = qemu_input_is_absolute(scon->dcl.con) || absolute_enabled;
    const char *notice = pointer_is_absolute ? "The mouse is free, Ctrl+Alt+G captures it again" : "The mouse is free, click into the picture to capture it again";
    fvm3dx_view_show_notice(scon->view, notice);
    sdl2_redraw(scon);
#endif
}

#ifdef CONFIG_OPENGL
static void sdl2_view_save_screenshot(struct sdl2_console *scon)
{
    Error *error = NULL;
    g_autofree char *path = fvm3dx_view_new_screenshot_path(scon->view);
    if (path == NULL) {
        return;
    }
    sdl2_gl_save_picture(scon, path, &error);
    fvm3dx_view_report_screenshot(scon->view, path, error);
}
#endif

static void toggle_full_screen(struct sdl2_console *scon)
{
    gui_fullscreen = !gui_fullscreen;
    mouse_released_in_full_screen = false;
#ifdef CONFIG_OPENGL
    pointer_in_bars = false;
    bars_hold_button = false;
    if (scon->view != NULL) {
        fvm3dx_view_set_full_screen(scon->view, gui_fullscreen);
    }
#endif
    if (gui_fullscreen) {
        SDL_SetWindowFullscreen(scon->real_window,
                                SDL_WINDOW_FULLSCREEN_DESKTOP);
        gui_saved_grab = gui_grab;
        sdl_grab_start(scon);
    } else {
        if (!gui_saved_grab) {
            sdl_grab_end(scon);
        }
        SDL_SetWindowFullscreen(scon->real_window, 0);
        /* fvm3dx: back in the middle of its monitor (sdl2_window_place_after_full_screen()). */
        sdl2_window_place_after_full_screen(scon);
    }
    grab_resync(scon);
    sdl2_redraw(scon);
}

static int get_mod_state(void)
{
    SDL_Keymod mod = SDL_GetModState();

    if (alt_grab) {
        return (mod & (gui_grab_code | KMOD_LSHIFT)) ==
            (gui_grab_code | KMOD_LSHIFT);
    } else if (ctrl_grab) {
        return (mod & KMOD_RCTRL) == KMOD_RCTRL;
    } else {
        return (mod & gui_grab_code) == gui_grab_code;
    }
}

#ifdef CONFIG_OPENGL
/* An open menu or question has the keyboard; Escape and Enter answer it, every other key does nothing. */
static void sdl2_bars_take_key(struct sdl2_console *scon, SDL_Scancode scancode)
{
    switch (scancode) {
    case SDL_SCANCODE_ESCAPE:
        fvm3dx_view_press_key(scon->view, FVM3DX_VIEW_KEY_ESCAPE);
        break;
    case SDL_SCANCODE_RETURN:
    case SDL_SCANCODE_KP_ENTER:
        fvm3dx_view_press_key(scon->view, FVM3DX_VIEW_KEY_RETURN);
        break;
    default:
        break;
    }
}
#endif

static void handle_keydown(SDL_Event *ev)
{
    int win;
    struct sdl2_console *scon = get_scon_from_window(ev->key.windowID);
    int gui_key_modifier_pressed = get_mod_state();

    if (!scon) {
        return;
    }

    scon->gui_keysym = false;

#ifdef CONFIG_OPENGL
    if (scon->view != NULL && fvm3dx_view_holds_input(scon->view)) {
        sdl2_bars_take_key(scon, ev->key.keysym.scancode);
        scon->gui_keysym = true;
        return;
    }
    const SDL_Keymod any_modifier = KMOD_CTRL | KMOD_ALT | KMOD_SHIFT | KMOD_GUI;
    bool plain_key = (SDL_GetModState() & any_modifier) == 0;
    if (scon->view != NULL && !gui_fullscreen && plain_key && ev->key.keysym.scancode == SDL_SCANCODE_F11) {
        if (!ev->key.repeat) {
            sdl2_toggle_bars(scon);
            sdl2_redraw(scon);
        }
        scon->gui_keysym = true;
        return;
    }
#endif

    if (!scon->ignore_hotkeys && gui_key_modifier_pressed && !ev->key.repeat) {
        switch (ev->key.keysym.scancode) {
        case SDL_SCANCODE_2:
        case SDL_SCANCODE_3:
        case SDL_SCANCODE_4:
        case SDL_SCANCODE_5:
        case SDL_SCANCODE_6:
        case SDL_SCANCODE_7:
        case SDL_SCANCODE_8:
        case SDL_SCANCODE_9:
            if (gui_grab) {
                sdl_grab_end(scon);
            }

            win = ev->key.keysym.scancode - SDL_SCANCODE_1;
            if (win < sdl2_num_outputs) {
                sdl2_console[win].hidden = !sdl2_console[win].hidden;
                if (sdl2_console[win].real_window) {
                    if (sdl2_console[win].hidden) {
                        SDL_HideWindow(sdl2_console[win].real_window);
                    } else {
                        SDL_ShowWindow(sdl2_console[win].real_window);
                    }
                }
                sdl2_release_modifiers(scon);
                scon->gui_keysym = true;
            }
            break;
        case SDL_SCANCODE_F:
            toggle_full_screen(scon);
            scon->gui_keysym = true;
            break;
        case SDL_SCANCODE_T:
            /* fvm3dx: Ctrl+Alt+T switches the device's frame capture on and off (qemu_console_device_hotkey()). */
            if (qemu_console_device_hotkey('t')) {
                scon->gui_keysym = true;
            }
            break;
        case SDL_SCANCODE_S:
            /* fvm3dx: Ctrl+Alt+S switches the device's scaling on to the next mode (qemu_console_device_hotkey()). */
            if (qemu_console_device_hotkey('s')) {
                scon->gui_keysym = true;
            }
            break;
#ifdef CONFIG_OPENGL
        case SDL_SCANCODE_P:
            /* fvm3dx: Ctrl+Alt+P saves a screenshot, in full screen too, where the menu is out of reach. */
            if (scon->view != NULL) {
                sdl2_view_save_screenshot(scon);
                sdl2_redraw(scon);
                scon->gui_keysym = true;
            }
            break;
#endif
        case SDL_SCANCODE_G:
            scon->gui_keysym = true;
            if (!gui_grab) {
                sdl_grab_start(scon);
            } else {
                sdl_grab_end(scon);
                mouse_released_in_full_screen = gui_fullscreen;
                sdl2_notice_mouse_release(scon);
            }
            break;
        case SDL_SCANCODE_0:
            sdl2_window_resize(scon);
            if (!scon->opengl) {
                /* re-create scon->texture */
                sdl2_2d_switch(&scon->dcl, scon->surface);
            }
            scon->gui_keysym = true;
            break;
#if 0
        case SDL_SCANCODE_KP_PLUS:
        case SDL_SCANCODE_KP_MINUS:
            if (!gui_fullscreen) {
                int scr_w, scr_h;
                int width, height;
                SDL_GetWindowSize(scon->real_window, &scr_w, &scr_h);

                width = MAX(scr_w + (ev->key.keysym.scancode ==
                                     SDL_SCANCODE_KP_PLUS ? 50 : -50),
                            160);
                height = (surface_height(scon->surface) * width) /
                    surface_width(scon->surface);
                fprintf(stderr, "%s: scale to %dx%d\n",
                        __func__, width, height);
                sdl_scale(scon, width, height);
                sdl2_redraw(scon);
                scon->gui_keysym = true;
            }
#endif
        default:
            break;
        }
    }
    if (!scon->gui_keysym) {
        sdl2_process_key(scon, &ev->key);
    }
}

static void handle_keyup(SDL_Event *ev)
{
    struct sdl2_console *scon = get_scon_from_window(ev->key.windowID);

    if (!scon) {
        return;
    }

    scon->ignore_hotkeys = false;
    sdl2_process_key(scon, &ev->key);
}

static void handle_textinput(SDL_Event *ev)
{
    struct sdl2_console *scon = get_scon_from_window(ev->text.windowID);
    QemuConsole *con = scon ? scon->dcl.con : NULL;

    if (!con) {
        return;
    }

    if (!scon->gui_keysym && QEMU_IS_TEXT_CONSOLE(con)) {
        qemu_text_console_put_string(QEMU_TEXT_CONSOLE(con), ev->text.text, strlen(ev->text.text));
    }
}

/* fvm3dx: the pointer is warped back to the middle once it leaves the middle half of the window, and the motion that warp makes is swallowed.
 * Where relative mode works the pointer never leaves the middle, and this never warps. */
static int warp_target_x = -1;
static int warp_target_y = -1;

static bool motion_is_our_own_warp(SDL_Event *ev)
{
    if (warp_target_x < 0 || ev->motion.x != warp_target_x || ev->motion.y != warp_target_y) {
        return false;
    }
    warp_target_x = -1;
    warp_target_y = -1;
    return true;
}

static void keep_pointer_in_window(struct sdl2_console *scon, SDL_Event *ev)
{
    int window_width = 0;
    int window_height = 0;

    if (!gui_grab || qemu_input_is_absolute(scon->dcl.con) || absolute_enabled) {
        return;
    }
    SDL_GetWindowSize(scon->real_window, &window_width, &window_height);
    if (window_width <= 0 || window_height <= 0) {
        return;
    }
    const int centre_x = window_width / 2;
    const int centre_y = window_height / 2;
    const int slack_x = window_width / 4;
    const int slack_y = window_height / 4;
    bool near_centre = abs(ev->motion.x - centre_x) < slack_x && abs(ev->motion.y - centre_y) < slack_y;
    if (near_centre) {
        return;
    }
    warp_target_x = centre_x;
    warp_target_y = centre_y;
    SDL_WarpMouseInWindow(scon->real_window, centre_x, centre_y);
}

static void handle_mousemotion(SDL_Event *ev)
{
    int max_x, max_y;
    struct sdl2_console *scon = get_scon_from_window(ev->motion.windowID);
    int scr_w, scr_h, x, y, dx, dy;

    if (!scon || !qemu_console_is_graphic(scon->dcl.con)) {
        return;
    }
    if (motion_is_our_own_warp(ev)) {
        return;
    }
    const bool button_unchanged = false;
    if (sdl2_bars_take_mouse(scon, ev->motion.x, ev->motion.y, button_unchanged, bars_hold_button)) {
        return;
    }

    SDL_GetWindowSize(scon->real_window, &scr_w, &scr_h);
    /* fvm3dx: the scaling below divides by the window size. */
    if (scr_w <= 0 || scr_h <= 0) {
        return;
    }
    if (qemu_input_is_absolute(scon->dcl.con) || absolute_enabled) {
        max_x = scr_w - 1;
        max_y = scr_h - 1;
        if (gui_grab && !gui_fullscreen
            && (ev->motion.x == 0 || ev->motion.y == 0 ||
                ev->motion.x == max_x || ev->motion.y == max_y)) {
            sdl_grab_end(scon);
        }
        if (!gui_grab && !mouse_released_in_full_screen &&
            (ev->motion.x > 0 && ev->motion.x < max_x &&
             ev->motion.y > 0 && ev->motion.y < max_y)) {
            sdl_grab_start(scon);
        }
    }
    /* fvm3dx: through the rectangle the picture is shown in, so the pointer lands where it is seen. */
    sdl2_window_point_to_surface(scon, ev->motion.x, ev->motion.y, &x, &y);
    /* fvm3dx: only the absolute position belongs in guest surface coordinates. A relative device delivers counts; scaling them by surface over
     * window divides every movement as soon as the window is larger than the guest surface, and the integer division swallows small ones whole --
     * the pointer of a first-person game crawls. The buttons a motion carries are the ones the guest holds (SDL's may keep a lost release). */
    dx = ev->motion.xrel;
    dy = ev->motion.yrel;
    if (gui_grab || qemu_input_is_absolute(scon->dcl.con) || absolute_enabled) {
        sdl_send_mouse_event(scon, dx, dy, x, y, mouse_button_state);
    }
    keep_pointer_in_window(scon, ev);
}

static void handle_mousebutton(SDL_Event *ev)
{
    /* fvm3dx: not SDL_GetMouseState(), which may still hold a button whose release was lost. */
    int buttonstate = mouse_button_state;
    SDL_MouseButtonEvent *bev;
    struct sdl2_console *scon = get_scon_from_window(ev->button.windowID);
    int x, y;

    if (!scon || !qemu_console_is_graphic(scon->dcl.con)) {
        return;
    }

    bev = &ev->button;
    bool is_left = bev->button == SDL_BUTTON_LEFT;
    bool is_down = ev->type == SDL_MOUSEBUTTONDOWN;
    if (sdl2_bars_take_mouse(scon, bev->x, bev->y, is_left, is_down)) {
        return;
    }
    /* fvm3dx: through the rectangle the picture is shown in, like a motion. */
    sdl2_window_point_to_surface(scon, bev->x, bev->y, &x, &y);

    if (!gui_grab && !qemu_input_is_absolute(scon->dcl.con)) {
        if (ev->type == SDL_MOUSEBUTTONUP && bev->button == SDL_BUTTON_LEFT) {
            /* start grabbing all events */
            sdl_grab_start(scon);
        }
    } else {
        /* fvm3dx: a click may take the grab again, but only after the pointer really got away: every reassertion moves the pointer, and a click
         * whose pointer moves lands somewhere else. */
        bool released_left = ev->type == SDL_MOUSEBUTTONUP && bev->button == SDL_BUTTON_LEFT;
        if (released_left && gui_grab && grab_escaped && !qemu_input_is_absolute(scon->dcl.con)) {
            grab_reassert(scon);
        }
        if (ev->type == SDL_MOUSEBUTTONDOWN) {
            buttonstate |= SDL_BUTTON(bev->button);
        } else {
            buttonstate &= ~SDL_BUTTON(bev->button);
        }
        sdl_send_mouse_event(scon, 0, 0, x, y, buttonstate);
    }
}

static void handle_mousewheel(SDL_Event *ev)
{
    struct sdl2_console *scon = get_scon_from_window(ev->wheel.windowID);
    SDL_MouseWheelEvent *wev = &ev->wheel;
    InputButton btn;

    if (!scon || !qemu_console_is_graphic(scon->dcl.con)) {
        return;
    }
    if (pointer_in_bars) {
#ifdef CONFIG_OPENGL
        fvm3dx_view_turn_wheel(scon->view, wev->y);
#endif
        return;
    }

    if (wev->y > 0) {
        btn = INPUT_BUTTON_WHEEL_UP;
    } else if (wev->y < 0) {
        btn = INPUT_BUTTON_WHEEL_DOWN;
    } else if (wev->x < 0) {
        btn = INPUT_BUTTON_WHEEL_RIGHT;
    } else if (wev->x > 0) {
        btn = INPUT_BUTTON_WHEEL_LEFT;
    } else {
        return;
    }

    qemu_input_queue_btn(scon->dcl.con, btn, true);
    qemu_input_event_sync();
    qemu_input_queue_btn(scon->dcl.con, btn, false);
    qemu_input_event_sync();
}

/* fvm3dx: dead keys (^ and the accents of a German keyboard) never reach the guest while SDL text input is on -- the X input method takes them for a
 * composition and SDL sends no key event. The guest takes scancodes only, so text input stays on for the text consoles alone, where the monitor
 * and the serial console need it. SDL2 has one switch for all windows, and only the focused window gets keys, so it follows the focus. */
static void sdl_text_input_for_console(struct sdl2_console *scon)
{
    const bool text_console = QEMU_IS_TEXT_CONSOLE(scon->dcl.con);
    const bool text_input_active = SDL_IsTextInputActive();

    if (text_console && !text_input_active) {
        SDL_StartTextInput();
    } else if (!text_console && text_input_active) {
        SDL_StopTextInput();
    }
}

static void sdl2_window_close(struct sdl2_console *scon)
{
    bool allow_close = !scon->opts->has_window_close || scon->opts->window_close;
    if (allow_close) {
        window_close_request();
    }
}

#ifdef CONFIG_OPENGL
#ifndef WIN32
/* fvm3dx: when and where the title bar was pressed last, for a double click. SDL keeps a press that moves the window to itself and only says that there was one. */
static Uint32 title_press_ticks;
static SDL_Point title_press_point;
static bool title_was_pressed;
/* A double click was made; carried out after the release, since KWin no longer takes input when a window is maximized while it is being moved. */
static bool maximize_after_release;

/* A press on the title bar now, with the pointer there, is the second one of a double click. */
static bool sdl2_title_press_is_second(const SDL_Point *pointer)
{
    const Uint32 double_click_milliseconds = 500;
    const int double_click_radius = 4;
    if (!title_was_pressed) {
        return false;
    }
    Uint32 now = SDL_GetTicks();
    Uint32 milliseconds_since = now - title_press_ticks;
    int moved_x = abs(pointer->x - title_press_point.x);
    int moved_y = abs(pointer->y - title_press_point.y);
    bool is_quick = milliseconds_since <= double_click_milliseconds;
    bool is_near = moved_x <= double_click_radius && moved_y <= double_click_radius;
    return is_quick && is_near;
}
#endif

/* SDL tells no motion and no press of the mouse where the window manager moves or resizes the window; the bars and the grab need to know of it. */
static void sdl2_view_handle_hit_test(struct sdl2_console *scon)
{
    if (scon->view == NULL) {
        return;
    }
    SDL_Point pointer;
    int window_x = 0;
    int window_y = 0;
    SDL_GetGlobalMouseState(&pointer.x, &pointer.y);
    SDL_GetWindowPosition(scon->real_window, &window_x, &window_y);
    int inside_x = pointer.x - window_x;
    int inside_y = pointer.y - window_y;
    const bool button_unchanged = false;
    sdl2_bars_take_mouse(scon, inside_x, inside_y, button_unchanged, bars_hold_button);
#ifndef WIN32
    /* Under X11 the event means a press. Windows sends it for every motion, and maximizes on a double click by itself. */
    Fvm3dxViewZone zone = sdl2_view_zone_at(scon, inside_x, inside_y);
    bool on_title_bar = zone == FVM3DX_VIEW_ZONE_MOVE;
    /* One press can send the event twice (sdl2-compat). */
    const Uint32 same_press_milliseconds = 20;
    Uint32 now = SDL_GetTicks();
    Uint32 milliseconds_since = now - title_press_ticks;
    bool is_same_press = title_press_ticks != 0 && milliseconds_since < same_press_milliseconds;
    if (is_same_press) {
        return;
    }
    bool is_double_click = on_title_bar && sdl2_title_press_is_second(&pointer);
    title_was_pressed = on_title_bar && !is_double_click;
    title_press_ticks = now;
    title_press_point = pointer;
    maximize_after_release = is_double_click;
#endif
}
#endif

static void handle_windowevent(SDL_Event *ev)
{
    struct sdl2_console *scon = get_scon_from_window(ev->window.windowID);

    if (!scon) {
        return;
    }
#ifdef CONFIG_OPENGL
    sdl2_view_read_window(scon);
#endif

    switch (ev->window.event) {
    case SDL_WINDOWEVENT_RESIZED:
        {
            const int smallest_side = 1;
            Sdl2Bars bars = sdl2_shown_bars(scon);
            const int side_count = 2;
            int width_between = ev->window.data1 - bars.sides * side_count;
            int height_between = ev->window.data2 - bars.top - bars.bottom;
            QemuUIInfo info = {
                .width = MAX(width_between, smallest_side),
                .height = MAX(height_between, smallest_side),
            };
            qemu_console_set_ui_info(scon->dcl.con, &info, true);
        }
        grab_resync(scon);
        sdl2_redraw(scon);
        break;
    case SDL_WINDOWEVENT_EXPOSED:
        sdl2_redraw(scon);
        break;
    case SDL_WINDOWEVENT_FOCUS_GAINED:
        sdl_text_input_for_console(scon);
        if (grab_before_focus_loss) {
            grab_before_focus_loss = 0;
            sdl_grab_start(scon);
        } else {
            /* The grab survived the focus change on paper only. */
            grab_reassert(scon);
        }
        /* fall through */
    case SDL_WINDOWEVENT_ENTER:
        grab_escaped = 0;
        if (!gui_grab && (qemu_input_is_absolute(scon->dcl.con) || absolute_enabled)) {
            absolute_mouse_grab(scon);
        }
        grab_resync(scon);
        /* If a new console window opened using a hotkey receives the
         * focus, SDL sends another KEYDOWN event to the new window,
         * closing the console window immediately after.
         *
         * Work around this by ignoring further hotkey events until a
         * key is released.
         */
        scon->ignore_hotkeys = get_mod_state();
        break;
    case SDL_WINDOWEVENT_FOCUS_LOST:
        sdl_release_guest_input(scon);
#ifdef CONFIG_OPENGL
        if (scon->view != NULL) {
            fvm3dx_view_close_menus(scon->view);
        }
#endif
        grab_resync(scon);
        if (gui_grab && !gui_fullscreen) {
            grab_before_focus_loss = 1;
            sdl_grab_end(scon);
        }
        break;
    case SDL_WINDOWEVENT_RESTORED:
        qemu_console_listener_set_refresh(&scon->dcl, GUI_REFRESH_INTERVAL_DEFAULT);
        break;
    case SDL_WINDOWEVENT_MINIMIZED:
        qemu_console_listener_set_refresh(&scon->dcl, 500);
        break;
    case SDL_WINDOWEVENT_CLOSE:
        if (qemu_console_is_graphic(scon->dcl.con)) {
            sdl2_window_close(scon);
        } else {
            SDL_HideWindow(scon->real_window);
            scon->hidden = true;
        }
        break;
    case SDL_WINDOWEVENT_LEAVE:
#ifdef CONFIG_OPENGL
        if (scon->view != NULL && !bars_hold_button) {
            pointer_in_bars = false;
            fvm3dx_view_pointer_left(scon->view);
        }
#endif
        /* fvm3dx: the pointer walked out of a window we hold it in; whatever SDL reports, the grab is not in force. */
        grab_escaped = gui_grab;
        grab_reassert(scon);
        break;
    case SDL_WINDOWEVENT_SHOWN:
        scon->hidden = false;
        /* fvm3dx: a window hidden and shown again keeps the grab on paper and loses it in fact. */
        grab_reassert(scon);
        break;
    case SDL_WINDOWEVENT_HIDDEN:
        scon->hidden = true;
        break;
#ifdef CONFIG_OPENGL
    case SDL_WINDOWEVENT_HIT_TEST:
        sdl2_view_handle_hit_test(scon);
        break;
#endif
    }
}

#ifdef CONFIG_OPENGL
/* What the bars say about the machine; asked for a few times a second, and at once after a command. */
static void sdl2_view_update_status(struct sdl2_console *scon)
{
    Fvm3dxViewStatus status = { 0 };
    fvm3dx_view_read_status(scon->dcl.con, &status);
    status.mouse_is_caught = gui_grab;
    status.mouse_is_raw = relative_mouse_mode_wanted();
    if (scon->surface != NULL) {
        status.guest_width = surface_width(scon->surface);
        status.guest_height = surface_height(scon->surface);
    }
    fvm3dx_view_set_status(scon->view, &status);
    /* The app may have put an image in. */
    fvm3dx_view_load_recent_images(scon->view);
}

static void sdl2_view_run_window_command(struct sdl2_console *scon, Fvm3dxViewCommand command)
{
    switch (command) {
    case FVM3DX_VIEW_COMMAND_MOUSE_RAW:
        relative_mouse_mode = !relative_mouse_mode_wanted();
        grab_reassert(scon);
        break;
    case FVM3DX_VIEW_COMMAND_SCREENSHOT:
        sdl2_view_save_screenshot(scon);
        break;
    case FVM3DX_VIEW_COMMAND_FULL_SCREEN:
        toggle_full_screen(scon);
        break;
    case FVM3DX_VIEW_COMMAND_GUEST_SIZE:
        sdl2_window_resize(scon);
        break;
    case FVM3DX_VIEW_COMMAND_TOGGLE_BARS:
        sdl2_toggle_bars(scon);
        sdl2_redraw(scon);
        break;
    case FVM3DX_VIEW_COMMAND_MINIMIZE:
        fvm3dx_view_pointer_left(scon->view);
        SDL_MinimizeWindow(scon->real_window);
        break;
    case FVM3DX_VIEW_COMMAND_MAXIMIZE:
        sdl2_toggle_maximized(scon);
        break;
    case FVM3DX_VIEW_COMMAND_CLOSE:
        sdl2_window_close(scon);
        break;
    default:
        break;
    }
}

/* Without bars the window gets the window manager's decoration. */
static void sdl2_view_replace_failed(struct sdl2_console *scon)
{
    bool has_failed = fvm3dx_view_has_failed(scon->view);
    Uint32 window_flags = SDL_GetWindowFlags(scon->real_window);
    bool is_borderless = (window_flags & SDL_WINDOW_BORDERLESS) != 0;
    if (!has_failed || !is_borderless) {
        return;
    }
    SDL_SetWindowBordered(scon->real_window, SDL_TRUE);
    sdl2_window_resize(scon);
}

#ifndef WIN32
static void sdl2_view_finish_double_click(struct sdl2_console *scon)
{
    if (!maximize_after_release) {
        return;
    }
    Uint32 held_buttons = SDL_GetGlobalMouseState(NULL, NULL);
    bool left_is_held = (held_buttons & SDL_BUTTON_LMASK) != 0;
    if (left_is_held) {
        return;
    }
    maximize_after_release = false;
    sdl2_toggle_maximized(scon);
}
#endif

/* Runs what the user chose in the bars, and keeps what they say up to date. */
static void sdl2_view_work(struct sdl2_console *scon)
{
    const Uint32 status_milliseconds = 250;
    static Uint32 next_status_ticks;
    if (scon->view == NULL || scon->real_window == NULL) {
        return;
    }
    sdl2_view_replace_failed(scon);
#ifndef WIN32
    sdl2_view_finish_double_click(scon);
#endif
    Uint32 now = SDL_GetTicks();
    Fvm3dxViewCommand command = fvm3dx_view_take_command(scon->view);
    if (command != FVM3DX_VIEW_COMMAND_NONE) {
        bool has_run = fvm3dx_view_run_command(scon->view, scon->dcl.con, command);
        if (!has_run) {
            sdl2_view_run_window_command(scon, command);
        }
        next_status_ticks = now;
    }
    if (SDL_TICKS_PASSED(now, next_status_ticks)) {
        sdl2_view_update_status(scon);
        next_status_ticks = now + status_milliseconds;
    }
}
#endif

void sdl2_poll_events(struct sdl2_console *scon)
{
    SDL_Event ev1, *ev = &ev1;
    bool allow_close = true;
    int idle = 1;

    if (scon->last_vm_running != runstate_is_running()) {
        scon->last_vm_running = runstate_is_running();
        sdl_update_caption(scon);
    }

    while (SDL_PollEvent(ev)) {
        switch (ev->type) {
        case SDL_KEYDOWN:
            idle = 0;
            handle_keydown(ev);
            break;
        case SDL_KEYUP:
            idle = 0;
            handle_keyup(ev);
            break;
        case SDL_TEXTINPUT:
            idle = 0;
            handle_textinput(ev);
            break;
        case SDL_QUIT:
            if (scon->opts->has_window_close && !scon->opts->window_close) {
                allow_close = false;
            }
            if (allow_close) {
                window_close_request();
            }
            break;
        case SDL_MOUSEMOTION:
            idle = 0;
            handle_mousemotion(ev);
            break;
        case SDL_MOUSEBUTTONDOWN:
        case SDL_MOUSEBUTTONUP:
            idle = 0;
            handle_mousebutton(ev);
            break;
        case SDL_MOUSEWHEEL:
            idle = 0;
            handle_mousewheel(ev);
            break;
        case SDL_WINDOWEVENT:
            handle_windowevent(ev);
            break;
        case SDL_CLIPBOARDUPDATE:
            sdl2_clipboard_update();
            break;
        default:
            break;
        }
    }

#ifdef CONFIG_OPENGL
    sdl2_view_work(scon);
#endif

    if (idle) {
        if (scon->idle_counter < SDL2_MAX_IDLE_COUNT) {
            scon->idle_counter++;
            if (scon->idle_counter >= SDL2_MAX_IDLE_COUNT) {
                scon->dcl.update_interval = GUI_REFRESH_INTERVAL_DEFAULT;
            }
        }
    } else {
        scon->idle_counter = 0;
        scon->dcl.update_interval = SDL2_REFRESH_INTERVAL_BUSY;
    }
}

static void sdl_mouse_warp(DisplayChangeListener *dcl,
                           int x, int y, bool on)
{
    struct sdl2_console *scon = container_of(dcl, struct sdl2_console, dcl);

    if (!qemu_console_is_graphic(scon->dcl.con)) {
        return;
    }

    if (on) {
        if (!guest_cursor) {
            sdl_show_cursor(scon);
        }
        if (!pointer_in_bars && (gui_grab || qemu_input_is_absolute(scon->dcl.con) || absolute_enabled)) {
            SDL_SetCursor(guest_sprite);
            if (!qemu_input_is_absolute(scon->dcl.con) && !absolute_enabled) {
                SDL_WarpMouseInWindow(scon->real_window, x, y);
            }
        }
    } else if (gui_grab) {
        sdl_hide_cursor(scon);
    }
    guest_cursor = on;
    guest_x = x, guest_y = y;
}

static void sdl_mouse_define(DisplayChangeListener *dcl,
                             QEMUCursor *c)
{

    if (guest_sprite) {
        SDL_FreeCursor(guest_sprite);
    }

    if (guest_sprite_surface) {
        SDL_FreeSurface(guest_sprite_surface);
    }

    guest_sprite_surface =
        SDL_CreateRGBSurfaceFrom(c->data, c->width, c->height, 32, c->width * 4,
                                 0xff0000, 0x00ff00, 0xff, 0xff000000);

    if (!guest_sprite_surface) {
        fprintf(stderr, "Failed to make rgb surface from %p\n", c);
        return;
    }
    guest_sprite = SDL_CreateColorCursor(guest_sprite_surface,
                                         c->hot_x, c->hot_y);
    if (!guest_sprite) {
        fprintf(stderr, "Failed to make color cursor from %p\n", c);
        return;
    }
    if (guest_cursor && !pointer_in_bars &&
        (gui_grab || qemu_input_is_absolute(dcl->con) || absolute_enabled)) {
        SDL_SetCursor(guest_sprite);
    }
}

static void sdl_cleanup(void)
{
    int i;

    if (!sdl2_console) {
        return;
    }

    qemu_remove_mouse_mode_change_notifier(&mouse_mode_notifier);

    for (i = 0; i < sdl2_num_outputs; i++) {
        qemu_console_unregister_listener(&sdl2_console[i].dcl);
        qkbd_state_free(sdl2_console[i].kbd);
        sdl2_window_destroy(&sdl2_console[i]);
#ifdef CONFIG_OPENGL
        fvm3dx_view_cancel_insertion();
        g_clear_pointer(&sdl2_console[i].view, fvm3dx_view_free);
#endif
    }
    g_clear_pointer(&sdl2_console, g_free);
    sdl2_num_outputs = 0;

    g_clear_pointer(&guest_sprite, SDL_FreeCursor);
    g_clear_pointer(&guest_sprite_surface, SDL_FreeSurface);
    g_clear_pointer(&sdl_cursor_hidden, SDL_FreeCursor);
    SDL_QuitSubSystem(SDL_INIT_VIDEO);
}

static const DisplayChangeListenerOps dcl_2d_ops = {
    .dpy_name             = "sdl2-2d",
    .dpy_gfx_update       = sdl2_2d_update,
    .dpy_gfx_switch       = sdl2_2d_switch,
    .dpy_gfx_check_format = sdl2_2d_check_format,
    .dpy_refresh          = sdl2_2d_refresh,
    .dpy_mouse_set        = sdl_mouse_warp,
    .dpy_cursor_define    = sdl_mouse_define,
};

#ifdef CONFIG_OPENGL
static const DisplayChangeListenerOps dcl_gl_ops = {
    .dpy_name                = "sdl2-gl",
    .dpy_gfx_update          = sdl2_gl_update,
    .dpy_gfx_switch          = sdl2_gl_switch,
    .dpy_gfx_check_format    = console_gl_check_format,
    .dpy_refresh             = sdl2_gl_refresh,
    .dpy_mouse_set           = sdl_mouse_warp,
    .dpy_cursor_define       = sdl_mouse_define,

    .dpy_gl_scanout_disable  = sdl2_gl_scanout_disable,
    .dpy_gl_scanout_texture  = sdl2_gl_scanout_texture,
    .dpy_gl_update           = sdl2_gl_scanout_flush,

    /* fvm3dx: on Windows for pictures in the host's memory (ui/sdl2-gl.c). */
#if defined(CONFIG_GBM) || defined(WIN32)
    .dpy_gl_scanout_dmabuf   = sdl2_gl_scanout_dmabuf,
    .dpy_gl_release_dmabuf   = sdl2_gl_release_dmabuf,
    .dpy_has_dmabuf          = sdl2_gl_has_dmabuf,
#endif
};

static bool
sdl2_gl_is_compatible_dcl(DisplayGLCtx *dgc,
                          DisplayChangeListener *dcl)
{
    return dcl->ops == &dcl_gl_ops;
}

static const DisplayGLCtxOps gl_ctx_ops = {
    .dpy_gl_ctx_is_compatible_dcl = sdl2_gl_is_compatible_dcl,
    .dpy_gl_ctx_create       = sdl2_gl_create_context,
    .dpy_gl_ctx_destroy      = sdl2_gl_destroy_context,
    .dpy_gl_ctx_make_current = sdl2_gl_make_context_current,
};
#endif

static void sdl2_display_early_init(DisplayOptions *o)
{
    assert(o->type == DISPLAY_TYPE_SDL);
    if (o->has_gl && o->gl) {
#ifdef CONFIG_OPENGL
        display_opengl = 1;
#endif
    }
}

static void sdl2_set_hint_x11_force_egl(void)
{
#if defined(SDL_HINT_VIDEO_X11_FORCE_EGL) && defined(CONFIG_OPENGL) && \
    defined(CONFIG_X11)
    Display *x_disp = XOpenDisplay(NULL);
    EGLDisplay egl_display;

    if (!x_disp) {
        return;
    }

    /* Prefer EGL over GLX to get dma-buf support. */
    egl_display = qemu_egl_get_display((EGLNativeDisplayType)x_disp,
                                       EGL_PLATFORM_X11_KHR);

    if (egl_display != EGL_NO_DISPLAY) {
        /*
         * Setting X11_FORCE_EGL hint doesn't make SDL to prefer X11 over
         * Wayland. SDL will use Wayland driver even if XWayland presents.
         * It's always safe to set the hint even if X11 is not used by SDL.
         * SDL will work regardless of the hint.
         */
        SDL_SetHint(SDL_HINT_VIDEO_X11_FORCE_EGL, "1");
        eglTerminate(egl_display);
    }

    XCloseDisplay(x_disp);
#endif
}

static void sdl2_display_init(DisplayState *ds, DisplayOptions *o)
{
    uint8_t data = 0;
    int i;
    SDL_SysWMinfo info;
    SDL_Surface *icon = NULL;
    char *dir;

    assert(o->type == DISPLAY_TYPE_SDL);

    if (SDL_GetHintBoolean("QEMU_ENABLE_SDL_LOGGING", SDL_FALSE)) {
        SDL_LogSetAllPriority(SDL_LOG_PRIORITY_VERBOSE);
    }

    if (SDL_Init(SDL_INIT_VIDEO)) {
        fprintf(stderr, "Could not initialize SDL(%s) - exiting\n",
                SDL_GetError());
        exit(1);
    }
#ifdef SDL_HINT_VIDEO_X11_NET_WM_BYPASS_COMPOSITOR /* only available since SDL 2.0.8 */
    SDL_SetHint(SDL_HINT_VIDEO_X11_NET_WM_BYPASS_COMPOSITOR, "0");
#endif
    SDL_SetHint(SDL_HINT_GRAB_KEYBOARD, "1");
#ifdef SDL_HINT_ALLOW_ALT_TAB_WHILE_GRABBED
    SDL_SetHint(SDL_HINT_ALLOW_ALT_TAB_WHILE_GRABBED, "0");
#endif
    SDL_SetHint(SDL_HINT_WINDOWS_NO_CLOSE_ON_ALT_F4, "1");
    SDL_SetHint(SDL_HINT_MOUSE_EMULATE_WARP_WITH_RELATIVE, "0");
    sdl2_set_hint_x11_force_egl();
#if defined(CONFIG_OPENGL) && defined(WIN32)
    /* fvm3dx: a window without decoration keeps the styles by which Windows resizes, maximizes and snaps it. */
    SDL_SetHint("SDL_BORDERLESS_RESIZABLE_STYLE", "1");
#endif
    SDL_EnableScreenSaver();
    memset(&info, 0, sizeof(info));
    SDL_VERSION(&info.version);

    gui_fullscreen = o->has_full_screen && o->full_screen;

    if (o->u.sdl.has_grab_mod) {
        if (o->u.sdl.grab_mod == HOT_KEY_MOD_LSHIFT_LCTRL_LALT) {
            alt_grab = true;
        } else if (o->u.sdl.grab_mod == HOT_KEY_MOD_RCTRL) {
            ctrl_grab = true;
        }
    }

    for (i = 0;; i++) {
        QemuConsole *con = qemu_console_lookup_by_index(i);
        if (!con) {
            break;
        }
    }
    sdl2_num_outputs = i;
    if (sdl2_num_outputs == 0) {
        return;
    }
    sdl2_console = g_new0(struct sdl2_console, sdl2_num_outputs);
    for (i = 0; i < sdl2_num_outputs; i++) {
        QemuConsole *con = qemu_console_lookup_by_index(i);
        const DisplayChangeListenerOps *ops = &dcl_2d_ops;
        assert(con != NULL);
        if (!qemu_console_is_graphic(con) &&
            qemu_console_get_index(con) != 0) {
            sdl2_console[i].hidden = true;
        }
        sdl2_console[i].idx = i;
        sdl2_console[i].opts = o;
#ifdef CONFIG_OPENGL
        sdl2_console[i].opengl = display_opengl;
        sdl2_console[i].dgc.ops = display_opengl ? &gl_ctx_ops : NULL;
        ops = display_opengl ? &dcl_gl_ops : &dcl_2d_ops;
#else
        sdl2_console[i].opengl = 0;
#endif
        sdl2_console[i].kbd = qkbd_state_init(con);
#ifdef CONFIG_OPENGL
        if (display_opengl) {
            qemu_console_set_display_gl_ctx(con, &sdl2_console[i].dgc);
            sdl2_gl_console_init(&sdl2_console[i]);
            const int first_console = 0;
            bool has_bars = i == first_console && qemu_console_is_graphic(con);
            if (has_bars) {
                sdl2_console[i].view = fvm3dx_view_new(qemu_name);
                fvm3dx_view_load_recent_images(sdl2_console[i].view);
                if (gui_fullscreen) {
                    fvm3dx_view_set_full_screen(sdl2_console[i].view, gui_fullscreen);
                }
            }
        }
#endif
        qemu_console_register_listener(con, &sdl2_console[i].dcl, ops);
#if defined(SDL_VIDEO_DRIVER_WINDOWS) || defined(SDL_VIDEO_DRIVER_X11)
        if (SDL_GetWindowWMInfo(sdl2_console[i].real_window, &info)) {
#if defined(SDL_VIDEO_DRIVER_WINDOWS)
            qemu_console_set_window_id(con, (uintptr_t)info.info.win.window);
#elif defined(SDL_VIDEO_DRIVER_X11)
            qemu_console_set_window_id(con, info.info.x11.window);
#endif
        }
#endif
    }

#ifdef CONFIG_SDL_IMAGE
    dir = get_relocated_path(CONFIG_QEMU_ICONDIR "/hicolor/128x128/apps/qemu.png");
    icon = IMG_Load(dir);
#else
    /* Load a 32x32x4 image. White pixels are transparent. */
    dir = get_relocated_path(CONFIG_QEMU_ICONDIR "/hicolor/32x32/apps/qemu.bmp");
    icon = SDL_LoadBMP(dir);
    if (icon) {
        uint32_t colorkey = SDL_MapRGB(icon->format, 255, 255, 255);
        SDL_SetColorKey(icon, SDL_TRUE, colorkey);
    }
#endif
    g_free(dir);
    bool has_own_icon = false;
#ifdef CONFIG_OPENGL
    has_own_icon = sdl2_console[0].view != NULL;
#endif
    if (icon && !has_own_icon) {
        SDL_SetWindowIcon(sdl2_console[0].real_window, icon);
    }

    mouse_mode_notifier.notify = sdl_mouse_mode_change;
    qemu_add_mouse_mode_change_notifier(&mouse_mode_notifier);

    sdl_cursor_hidden = SDL_CreateCursor(&data, &data, 8, 1, 0, 0);
    sdl_cursor_normal = SDL_GetCursor();

    if (gui_fullscreen) {
        sdl_grab_start(&sdl2_console[0]);
    }

    sdl2_clipboard_init();

    /* SDL's event polling (in dpy_refresh) must happen on the main thread. */
    qemu_main = NULL;
}

static QemuDisplay qemu_display_sdl2 = {
    .type       = DISPLAY_TYPE_SDL,
    .early_init = sdl2_display_early_init,
    .init       = sdl2_display_init,
    .cleanup    = sdl_cleanup,
};

static void register_sdl1(void)
{
    qemu_display_register(&qemu_display_sdl2);
}

type_init(register_sdl1);

#ifdef CONFIG_OPENGL
module_dep("ui-opengl");
#endif
