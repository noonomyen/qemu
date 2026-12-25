/*
 * GTK UI -- clipboard support
 *
 * Copyright (C) 2021 Gerd Hoffmann <kraxel@redhat.com>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, see <http://www.gnu.org/licenses/>.
 *
 */

#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/main-loop.h"

#include "ui/gtk.h"

static const struct {
    QemuClipboardType type;
    const char *mime;
} clipboard_image_types[] = {
    { QEMU_CLIPBOARD_TYPE_IMAGE_PNG,  "image/png" },
    { QEMU_CLIPBOARD_TYPE_IMAGE_BMP,  "image/bmp" },
    { QEMU_CLIPBOARD_TYPE_IMAGE_TIFF, "image/tiff" },
    { QEMU_CLIPBOARD_TYPE_IMAGE_JPG,  "image/jpeg" },
};

static const char *gd_clipboard_mime_for_type(QemuClipboardType type)
{
    size_t i;

    for (i = 0; i < ARRAY_SIZE(clipboard_image_types); i++) {
        if (clipboard_image_types[i].type == type) {
            return clipboard_image_types[i].mime;
        }
    }
    return NULL;
}

typedef struct GdClipboardRequest {
    QemuClipboardInfo *info;
    QemuClipboardType type;
} GdClipboardRequest;

static QemuClipboardSelection gd_find_selection(GtkDisplayState *gd,
                                                GtkClipboard *clipboard)
{
    QemuClipboardSelection s;

    for (s = 0; s < QEMU_CLIPBOARD_SELECTION__COUNT; s++) {
        if (gd->gtkcb[s] == clipboard) {
            return s;
        }
    }
    return QEMU_CLIPBOARD_SELECTION_CLIPBOARD;
}

static void gd_clipboard_get_data(GtkClipboard     *clipboard,
                                  GtkSelectionData *selection_data,
                                  guint             selection_info,
                                  gpointer          data)
{
    GtkDisplayState *gd = data;
    QemuClipboardSelection s = gd_find_selection(gd, clipboard);
    QemuClipboardType type;
    g_autoptr(QemuClipboardInfo) info = NULL;

    if (selection_info >= QEMU_CLIPBOARD_TYPE__COUNT) {
        return;
    }
    type = selection_info;

    info = qemu_clipboard_info(s);
    if (!info) {
        return;
    }
    qemu_clipboard_info_ref(info);

    qemu_clipboard_request(info, type);
    while (info == qemu_clipboard_info(s) &&
           info->types[type].available &&
           info->types[type].data == NULL) {
        main_loop_wait(false);
    }

    if (info == qemu_clipboard_info(s) && gd->cbowner[s] &&
        info->types[type].data) {
        if (type == QEMU_CLIPBOARD_TYPE_TEXT) {
            gtk_selection_data_set_text(selection_data,
                                        info->types[type].data,
                                        info->types[type].size);
        } else {
            GdkAtom target = gtk_selection_data_get_target(selection_data);
            gtk_selection_data_set(selection_data, target, 8,
                                   info->types[type].data,
                                   info->types[type].size);
        }
    } else {
        /* clipboard owner changed while waiting for the data */
    }
}

static void gd_clipboard_clear(GtkClipboard *clipboard,
                               gpointer data)
{
    GtkDisplayState *gd = data;
    QemuClipboardSelection s = gd_find_selection(gd, clipboard);

    gd->cbowner[s] = false;
}

static void gd_clipboard_update_info(GtkDisplayState *gd,
                                     QemuClipboardInfo *info)
{
    QemuClipboardSelection s = info->selection;
    bool self_update = info->owner == &gd->cbpeer;

    if (info != qemu_clipboard_info(s)) {
        gd->cbpending[s] = 0;
        if (!self_update) {
            g_autoptr(GtkTargetList) list = NULL;
            GtkTargetEntry *targets;
            gint n_targets;

            list = gtk_target_list_new(NULL, 0);
            if (info->types[QEMU_CLIPBOARD_TYPE_TEXT].available) {
                gtk_target_list_add_text_targets(list, QEMU_CLIPBOARD_TYPE_TEXT);
            }
            for (size_t i = 0; i < ARRAY_SIZE(clipboard_image_types); i++) {
                QemuClipboardType t = clipboard_image_types[i].type;
                if (info->types[t].available) {
                    GdkAtom atom =
                        gdk_atom_intern_static_string(clipboard_image_types[i].mime);
                    gtk_target_list_add(list, atom, 0, t);
                }
            }
            targets = gtk_target_table_new_from_list(list, &n_targets);

            gtk_clipboard_clear(gd->gtkcb[s]);
            if (targets) {
                gd->cbowner[s] = true;
                if (!gtk_clipboard_set_with_data(gd->gtkcb[s],
                                                 targets, n_targets,
                                                 gd_clipboard_get_data,
                                                 gd_clipboard_clear,
                                                 gd)) {
                    warn_report("Failed to set GTK clipboard");
                }

                gtk_target_table_free(targets, n_targets);
            }
        }
        return;
    }

    if (self_update) {
        return;
    }

    /*
     * Clipboard got updated, with data probably.  No action here, we
     * are waiting for updates in gd_clipboard_get_data().
     */
}

static void gd_clipboard_notify(Notifier *notifier, void *data)
{
    GtkDisplayState *gd =
        container_of(notifier, GtkDisplayState, cbpeer.notifier);
    QemuClipboardNotify *notify = data;

    switch (notify->type) {
    case QEMU_CLIPBOARD_UPDATE_INFO:
        gd_clipboard_update_info(gd, notify->info);
        return;
    case QEMU_CLIPBOARD_RESET_SERIAL:
        /* ignore */
        return;
    case QEMU_CLIPBOARD_PEER_UPDATE:
        /* ignore */
        return;
    }
}

static void
gd_clipboard_request_text_received_callback(GtkClipboard *clipboard,
                                            const gchar *text,
                                            gpointer data)
{
    QemuClipboardInfo *info = (QemuClipboardInfo *)data;

    if (text) {
        qemu_clipboard_set_data(info->owner, info, QEMU_CLIPBOARD_TYPE_TEXT,
                                strlen(text), text, true);
    }
    qemu_clipboard_info_unref(info);
}

static void
gd_clipboard_request_contents_received_callback(GtkClipboard *clipboard,
                                                GtkSelectionData *selection_data,
                                                gpointer data)
{
    g_autofree GdClipboardRequest *req = data;
    g_autoptr(QemuClipboardInfo) info = req->info;
    gint len = 0;
    const guchar *bytes = selection_data ?
        gtk_selection_data_get_data_with_length(selection_data, &len) : NULL;

    if (info != qemu_clipboard_info(info->selection)) {
        return;
    }

    if (bytes && len > 0) {
        qemu_clipboard_set_data(info->owner, info, req->type,
                                len, bytes, true);
    } else {
        qemu_clipboard_set_data(info->owner, info, req->type, 0, NULL, true);
    }
}

static void gd_clipboard_request(QemuClipboardInfo *info,
                                 QemuClipboardType type)
{
    GtkDisplayState *gd = container_of(info->owner, GtkDisplayState, cbpeer);
    const char *mime;

    switch (type) {
    case QEMU_CLIPBOARD_TYPE_TEXT:
        qemu_clipboard_info_ref(info);
        gtk_clipboard_request_text(gd->gtkcb[info->selection],
                                   gd_clipboard_request_text_received_callback,
                                   info);
        break;
    case QEMU_CLIPBOARD_TYPE_IMAGE_PNG:
    case QEMU_CLIPBOARD_TYPE_IMAGE_BMP:
    case QEMU_CLIPBOARD_TYPE_IMAGE_TIFF:
    case QEMU_CLIPBOARD_TYPE_IMAGE_JPG:
        mime = gd_clipboard_mime_for_type(type);
        if (mime) {
            GdClipboardRequest *req = g_new0(GdClipboardRequest, 1);
            req->info = qemu_clipboard_info_ref(info);
            req->type = type;
            gtk_clipboard_request_contents(
                gd->gtkcb[info->selection],
                gdk_atom_intern_static_string(mime),
                gd_clipboard_request_contents_received_callback,
                req);
        }
        break;
    default:
        break;
    }
}

static void gd_clipboard_owner_change_targets_received_callback(
    GtkClipboard *clipboard,
    GdkAtom *targets,
    gint n_targets,
    gpointer data)
{
    QemuClipboardInfo *info = (QemuClipboardInfo *)data;

    if (targets && n_targets > 0) {
        GdkAtom image_atoms[ARRAY_SIZE(clipboard_image_types)];

        if (gtk_targets_include_text(targets, n_targets)) {
            info->types[QEMU_CLIPBOARD_TYPE_TEXT].available = true;
        }
        for (size_t j = 0; j < ARRAY_SIZE(clipboard_image_types); j++) {
            image_atoms[j] =
                gdk_atom_intern_static_string(clipboard_image_types[j].mime);
        }
        for (gint i = 0; i < n_targets; i++) {
            for (size_t j = 0; j < ARRAY_SIZE(clipboard_image_types); j++) {
                if (targets[i] == image_atoms[j]) {
                    info->types[clipboard_image_types[j].type].available = true;
                }
            }
        }
    }

    qemu_clipboard_update(info);
    qemu_clipboard_info_unref(info);
}

static void gd_owner_change(GtkClipboard *clipboard,
                            GdkEvent *event,
                            gpointer data)
{
    GtkDisplayState *gd = data;
    QemuClipboardSelection s = gd_find_selection(gd, clipboard);
    QemuClipboardInfo *info;

    if (gd->cbowner[s]) {
        /* ignore notifications about our own grabs */
        return;
    }


    switch (event->owner_change.reason) {
    case GDK_OWNER_CHANGE_NEW_OWNER:
        info = qemu_clipboard_info_new(&gd->cbpeer, s);
        gtk_clipboard_request_targets(
            clipboard,
            gd_clipboard_owner_change_targets_received_callback,
            info);
        break;
    default:
        qemu_clipboard_peer_release(&gd->cbpeer, s);
        gd->cbowner[s] = false;
        break;
    }
}

void gd_clipboard_init(GtkDisplayState *gd)
{
    gd->cbpeer.name = "gtk";
    gd->cbpeer.notifier.notify = gd_clipboard_notify;
    gd->cbpeer.request = gd_clipboard_request;
    qemu_clipboard_peer_register(&gd->cbpeer);

    gd->gtkcb[QEMU_CLIPBOARD_SELECTION_CLIPBOARD] =
        gtk_clipboard_get(GDK_SELECTION_CLIPBOARD);
    gd->gtkcb[QEMU_CLIPBOARD_SELECTION_PRIMARY] =
        gtk_clipboard_get(GDK_SELECTION_PRIMARY);
    gd->gtkcb[QEMU_CLIPBOARD_SELECTION_SECONDARY] =
        gtk_clipboard_get(GDK_SELECTION_SECONDARY);

    g_signal_connect(gd->gtkcb[QEMU_CLIPBOARD_SELECTION_CLIPBOARD],
                     "owner-change", G_CALLBACK(gd_owner_change), gd);
    g_signal_connect(gd->gtkcb[QEMU_CLIPBOARD_SELECTION_PRIMARY],
                     "owner-change", G_CALLBACK(gd_owner_change), gd);
    g_signal_connect(gd->gtkcb[QEMU_CLIPBOARD_SELECTION_SECONDARY],
                     "owner-change", G_CALLBACK(gd_owner_change), gd);
}

void gd_clipboard_cleanup(GtkDisplayState *gd)
{
    if (!gd->cbpeer.name) {
        return;
    }
    qemu_clipboard_peer_unregister(&gd->cbpeer);
    g_signal_handlers_disconnect_by_data(
        gd->gtkcb[QEMU_CLIPBOARD_SELECTION_CLIPBOARD], gd);
    g_signal_handlers_disconnect_by_data(
        gd->gtkcb[QEMU_CLIPBOARD_SELECTION_PRIMARY], gd);
    g_signal_handlers_disconnect_by_data(
        gd->gtkcb[QEMU_CLIPBOARD_SELECTION_SECONDARY], gd);
    gd->cbpeer.name = NULL;
}
