/*
 * fvm3dx: the SDL window takes part in QEMU's clipboard (ui/clipboard.h).
 * Text the host's clipboard gets is offered to QEMU's clipboard, and handed over when a peer -- a device, an agent's chardev -- asks for it.
 * Only text, and only from the host into QEMU: what a peer offers stays out of the host's clipboard.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "ui/clipboard.h"
#include "ui/console.h"
#include "ui/sdl2.h"

#define SDL2_CLIPBOARD_PEER_NAME "sdl2"

static QemuClipboardPeer sdl2_clipboard_peer;

static void sdl2_clipboard_notify(Notifier *notifier, void *data)
{
    /* What the other peers offer does not go to the host. */
    (void)notifier;
    (void)data;
}

/* A peer asks for the text offered: SDL fetches it from the host's clipboard now. */
static void sdl2_clipboard_request(QemuClipboardInfo *info, QemuClipboardType type)
{
    if (type != QEMU_CLIPBOARD_TYPE_TEXT) {
        return;
    }
    char *text = SDL_GetClipboardText();
    size_t length = text != NULL ? strlen(text) : 0;
    const bool update = true;
    qemu_clipboard_set_data(&sdl2_clipboard_peer, info, type, length, text, update);
    SDL_free(text);
}

/* The host's clipboard changed (SDL_CLIPBOARDUPDATE): text is offered, anything else ends the offer. */
void sdl2_clipboard_update(void)
{
    SDL_bool has_text = SDL_HasClipboardText();
    if (!has_text) {
        qemu_clipboard_peer_release(&sdl2_clipboard_peer, QEMU_CLIPBOARD_SELECTION_CLIPBOARD);
        return;
    }
    QemuClipboardInfo *info = qemu_clipboard_info_new(&sdl2_clipboard_peer, QEMU_CLIPBOARD_SELECTION_CLIPBOARD);
    info->types[QEMU_CLIPBOARD_TYPE_TEXT].available = true;
    qemu_clipboard_update(info);
    qemu_clipboard_info_unref(info);
}

/* After SDL_Init: the text the host's clipboard holds already is offered too. */
void sdl2_clipboard_init(void)
{
    sdl2_clipboard_peer.name = SDL2_CLIPBOARD_PEER_NAME;
    sdl2_clipboard_peer.notifier.notify = sdl2_clipboard_notify;
    sdl2_clipboard_peer.request = sdl2_clipboard_request;
    qemu_clipboard_peer_register(&sdl2_clipboard_peer);
    sdl2_clipboard_update();
}
