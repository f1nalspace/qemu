/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 * QEMU UI Console
 */
#ifndef CONSOLE_PRIV_H
#define CONSOLE_PRIV_H

#include "ui/console.h"
#include "qemu/coroutine.h"
#include "qemu/timer.h"

struct QemuConsole {
    Object parent;

    int index;
    DisplayState *ds;
    DisplaySurface *surface;
    DisplayScanout scanout;
    DisplayGLCtx *gl;
    int gl_block;
    QEMUTimer *gl_unblock_timer;
    int window_id;
    QemuUIInfo ui_info;
    QEMUTimer *ui_timer;
    const GraphicHwOps *hw_ops;
    void *hw;
    CoQueue dump_queue;
    /* fvm3dx: the device holding this console, see qemu_console_set_takeover(). */
    const QemuConsoleTakeoverOps *takeover_ops;
    void *takeover_opaque;
    /* fvm3dx: the displays' own surface while the console is held, and whether a display has read the scanout back into it since. */
    DisplaySurface *held_surface;
    bool held_surface_live;
    /* fvm3dx: see qemu_console_set_scaling(). */
    QemuConsoleScaling scaling;
    /* fvm3dx: see qemu_console_set_zoom(); no zoom while the width or the height is 0. */
    int zoom_x;
    int zoom_y;
    int zoom_width;
    int zoom_height;

    QTAILQ_ENTRY(QemuConsole) next;
};

void qemu_text_console_update_size(QemuTextConsole *c);
void qemu_text_console_handle_keysym(QemuTextConsole *s, int keysym);

#endif
