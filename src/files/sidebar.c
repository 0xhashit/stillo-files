// The sidebar: Recent, Starred, Home and the standard folders, bookmarks, drives and volumes (mount, unmount,
// eject), network places and the Trash. Files dropped on a place move or copy there; a folder dropped on a
// heading or the empty space becomes a bookmark.
#include "files.h"
#include "window.h"
#include <string.h>

typedef enum { ROW_HEADING, ROW_PLACE, ROW_VIRTUAL, ROW_BOOKMARK, ROW_MOUNT, ROW_VOLUME, ROW_ACTION } RowKind;

typedef struct {
    GtkWindow *window;
    GtkWidget *box, *list;
    SidebarOpenFn open;
    gpointer data;
    GVolumeMonitor *monitor;
    GFileMonitor *bookmarks, *trash;
    GFile *selected;
    char *selected_virtual;
    gboolean trash_full;
    guint rebuild_id;
} Sidebar;

static void rebuild(Sidebar *sb);

static GtkWidget *heading(const char *text) {
    GtkWidget *row = gtk_list_box_row_new();
    gtk_style_context_add_class(gtk_widget_get_style_context(row), "heading");
    GtkWidget *l = gtk_label_new(text);
    gtk_label_set_xalign(GTK_LABEL(l), 0);
    gtk_container_add(GTK_CONTAINER(row), l);
    gtk_list_box_row_set_selectable(GTK_LIST_BOX_ROW(row), FALSE);
    gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(row), FALSE);
    g_object_set_data(G_OBJECT(row), "kind", GINT_TO_POINTER(ROW_HEADING));
    return row;
}

static void eject_done(GObject *src, GAsyncResult *res, gpointer data) {
    GtkWindow *window = data;
    g_autoptr(GError) error = NULL;
    gboolean ok;
    if (G_IS_DRIVE(src)) ok = g_drive_eject_with_operation_finish(G_DRIVE(src), res, &error);
    else if (g_object_get_data(src, "stillo-eject")) ok = g_mount_eject_with_operation_finish(G_MOUNT(src), res, &error);
    else ok = g_mount_unmount_with_operation_finish(G_MOUNT(src), res, &error);
    if (!ok && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_FAILED_HANDLED))
        ops_show_error(window, "The drive could not be removed safely", error);
}

static void eject_mount(GtkWindow *window, GMount *mount) {
    GMountOperation *op = gtk_mount_operation_new(window);
    GDrive *drive = g_mount_get_drive(mount);
    if (drive && g_drive_can_eject(drive)) {
        g_drive_eject_with_operation(drive, G_MOUNT_UNMOUNT_NONE, op, NULL, eject_done, window);
    } else if (g_mount_can_eject(mount)) {
        g_object_set_data(G_OBJECT(mount), "stillo-eject", GINT_TO_POINTER(1));
        g_mount_eject_with_operation(mount, G_MOUNT_UNMOUNT_NONE, op, NULL, eject_done, window);
    } else {
        g_object_set_data(G_OBJECT(mount), "stillo-eject", NULL);
        g_mount_unmount_with_operation(mount, G_MOUNT_UNMOUNT_NONE, op, NULL, eject_done, window);
    }
    g_clear_object(&drive);
    g_object_unref(op);
}

static void eject_clicked(GtkButton *b, gpointer data) {
    Sidebar *sb = data;
    GMount *mount = g_object_get_data(G_OBJECT(b), "mount");
    if (mount) eject_mount(sb->window, mount);
}

static GtkWidget *place_row(Sidebar *sb, RowKind kind, const char *label, GIcon *icon, const char *icon_name,
                            GFile *location, const char *virtual_kind, GMount *mount, GVolume *volume) {
    GtkWidget *row = gtk_list_box_row_new();
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 9);
    GtkWidget *img = icon ? gtk_image_new_from_gicon(icon, GTK_ICON_SIZE_MENU)
                          : gtk_image_new_from_icon_name(icon_name, GTK_ICON_SIZE_MENU);
    gtk_image_set_pixel_size(GTK_IMAGE(img), 16);
    gtk_style_context_add_class(gtk_widget_get_style_context(img), "place-icon");
    GtkWidget *l = gtk_label_new(label);
    gtk_label_set_xalign(GTK_LABEL(l), 0);
    gtk_label_set_ellipsize(GTK_LABEL(l), PANGO_ELLIPSIZE_END);
    gtk_box_pack_start(GTK_BOX(box), img, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), l, TRUE, TRUE, 0);
    if (mount && (g_mount_can_unmount(mount) || g_mount_can_eject(mount))) {
        GtkWidget *eject = gtk_button_new_from_icon_name("media-eject-symbolic", GTK_ICON_SIZE_MENU);
        gtk_style_context_add_class(gtk_widget_get_style_context(eject), "eject");
        gtk_widget_set_tooltip_text(eject, g_mount_can_eject(mount) ? "Eject" : "Unmount");
        gtk_widget_set_valign(eject, GTK_ALIGN_CENTER);
        g_object_set_data_full(G_OBJECT(eject), "mount", g_object_ref(mount), g_object_unref);
        g_signal_connect(eject, "clicked", G_CALLBACK(eject_clicked), sb);
        gtk_box_pack_end(GTK_BOX(box), eject, FALSE, FALSE, 0);
    }
    gtk_container_add(GTK_CONTAINER(row), box);
    gtk_widget_set_tooltip_text(row, NULL);
    if (location) {
        g_autofree char *tip = g_file_get_parse_name(location);
        gtk_widget_set_tooltip_text(row, tip);
    }
    g_object_set_data(G_OBJECT(row), "kind", GINT_TO_POINTER(kind));
    if (location) g_object_set_data_full(G_OBJECT(row), "location", g_object_ref(location), g_object_unref);
    if (virtual_kind) g_object_set_data_full(G_OBJECT(row), "virtual", g_strdup(virtual_kind), g_free);
    if (mount) g_object_set_data_full(G_OBJECT(row), "mount", g_object_ref(mount), g_object_unref);
    if (volume) g_object_set_data_full(G_OBJECT(row), "volume", g_object_ref(volume), g_object_unref);
    g_object_set_data_full(G_OBJECT(row), "label", g_strdup(label), g_free);
    return row;
}

static void add(Sidebar *sb, GtkWidget *row) {
    gtk_container_add(GTK_CONTAINER(sb->list), row);
}

static void add_special(Sidebar *sb, GUserDirectory which, const char *label, const char *icon) {
    const char *path = g_get_user_special_dir(which);
    if (!path || g_str_equal(path, g_get_home_dir()) || !g_file_test(path, G_FILE_TEST_IS_DIR)) return;
    g_autoptr(GFile) f = g_file_new_for_path(path);
    g_autofree char *base = g_path_get_basename(path);
    add(sb, place_row(sb, ROW_PLACE, label ? label : base, NULL, icon, f, NULL, NULL, NULL));
}

static void rebuild(Sidebar *sb) {
    GList *children = gtk_container_get_children(GTK_CONTAINER(sb->list));
    for (GList *l = children; l; l = l->next) gtk_widget_destroy(l->data);
    g_list_free(children);

    add(sb, place_row(sb, ROW_VIRTUAL, "Recent", NULL, "document-open-recent-symbolic", NULL, "recent", NULL, NULL));
    add(sb, place_row(sb, ROW_VIRTUAL, "Starred", NULL, "starred-symbolic", NULL, "starred", NULL, NULL));
    g_autoptr(GFile) home = g_file_new_for_path(g_get_home_dir());
    add(sb, place_row(sb, ROW_PLACE, "Home", NULL, "user-home-symbolic", home, NULL, NULL, NULL));
    add_special(sb, G_USER_DIRECTORY_DESKTOP, "Desktop", "user-desktop-symbolic");
    add_special(sb, G_USER_DIRECTORY_DOCUMENTS, "Documents", "folder-documents-symbolic");
    add_special(sb, G_USER_DIRECTORY_DOWNLOAD, "Downloads", "folder-download-symbolic");
    add_special(sb, G_USER_DIRECTORY_MUSIC, "Music", "folder-music-symbolic");
    add_special(sb, G_USER_DIRECTORY_PICTURES, "Pictures", "folder-pictures-symbolic");
    add_special(sb, G_USER_DIRECTORY_VIDEOS, "Videos", "folder-videos-symbolic");
    g_autoptr(GFile) trash = g_file_new_for_uri("trash:///");
    add(sb, place_row(sb, ROW_PLACE, "Trash", NULL, sb->trash_full ? "user-trash-full-symbolic" : "user-trash-symbolic",
                      trash, NULL, NULL, NULL));

    g_autoptr(GPtrArray) marks = bookmarks_load();
    if (marks->len) add(sb, heading("Favorites"));
    for (guint i = 0; i < marks->len; i++) {
        Bookmark *b = marks->pdata[i];
        g_autofree char *base = NULL;
        if (!b->label) {
            base = g_file_get_basename(b->file);
            if (!g_file_is_native(b->file)) {
                g_autofree char *uri = g_file_get_uri(b->file);
                g_autoptr(GUri) u = g_uri_parse(uri, G_URI_FLAGS_NONE, NULL);
                if (u && g_uri_get_host(u) && (!base || g_str_equal(base, "/"))) {
                    g_free(base);
                    base = g_strdup(g_uri_get_host(u));
                }
            }
        }
        const char *icon = g_file_is_native(b->file) ? "folder-symbolic" : "folder-remote-symbolic";
        add(sb, place_row(sb, ROW_BOOKMARK, b->label ? b->label : base, NULL, icon, b->file, NULL, NULL, NULL));
    }

    /* drives and volumes */
    add(sb, heading("Locations"));
    g_autoptr(GFile) root = g_file_new_for_path("/");
    add(sb, place_row(sb, ROW_PLACE, "Computer", NULL, "drive-harddisk-system-symbolic", root, NULL, NULL, NULL));
    GList *network_mounts = NULL;
    GList *volumes = g_volume_monitor_get_volumes(sb->monitor);
    for (GList *l = volumes; l; l = l->next) {
        GVolume *v = l->data;
        g_autoptr(GMount) m = g_volume_get_mount(v);
        g_autofree char *name = g_volume_get_name(v);
        g_autoptr(GIcon) icon = g_volume_get_symbolic_icon(v);
        if (m) {
            if (g_mount_is_shadowed(m)) continue;
            g_autoptr(GFile) r = g_mount_get_root(m);
            add(sb, place_row(sb, ROW_MOUNT, name, icon, NULL, r, NULL, m, v));
        } else {
            g_autofree char *cls = g_volume_get_identifier(v, G_VOLUME_IDENTIFIER_KIND_CLASS);
            if (g_strcmp0(cls, "network") == 0) continue;
            add(sb, place_row(sb, ROW_VOLUME, name, icon, NULL, NULL, NULL, NULL, v));
        }
    }
    g_list_free_full(volumes, g_object_unref);
    GList *mounts = g_volume_monitor_get_mounts(sb->monitor);
    for (GList *l = mounts; l; l = l->next) {
        GMount *m = l->data;
        g_autoptr(GVolume) v = g_mount_get_volume(m);
        if (v || g_mount_is_shadowed(m)) continue;
        g_autoptr(GFile) r = g_mount_get_root(m);
        if (!g_file_is_native(r)) {
            network_mounts = g_list_append(network_mounts, g_object_ref(m));
            continue;
        }
        g_autofree char *name = g_mount_get_name(m);
        g_autoptr(GIcon) icon = g_mount_get_symbolic_icon(m);
        add(sb, place_row(sb, ROW_MOUNT, name, icon, NULL, r, NULL, m, NULL));
    }
    g_list_free_full(mounts, g_object_unref);

    add(sb, heading("Network"));
    g_autoptr(GFile) network = g_file_new_for_uri("network:///");
    add(sb, place_row(sb, ROW_PLACE, "Network", NULL, "network-workgroup-symbolic", network, NULL, NULL, NULL));
    for (GList *l = network_mounts; l; l = l->next) {
        GMount *m = l->data;
        g_autoptr(GFile) r = g_mount_get_root(m);
        g_autofree char *name = g_mount_get_name(m);
        g_autoptr(GIcon) icon = g_mount_get_symbolic_icon(m);
        add(sb, place_row(sb, ROW_MOUNT, name, icon, NULL, r, NULL, m, NULL));
    }
    g_list_free_full(network_mounts, g_object_unref);
    add(sb, place_row(sb, ROW_ACTION, "Connect to Server…", NULL, "list-add-symbolic", NULL, "connect", NULL, NULL));
    gtk_widget_show_all(sb->list);
    sidebar_select(sb->box, sb->selected, sb->selected_virtual);
}

static gboolean rebuild_idle(gpointer data) {
    Sidebar *sb = data;
    sb->rebuild_id = 0;
    rebuild(sb);
    return G_SOURCE_REMOVE;
}

static void queue_rebuild(Sidebar *sb) {
    if (!sb->rebuild_id) sb->rebuild_id = g_timeout_add(150, rebuild_idle, sb);
}

static void volumes_changed(GVolumeMonitor *m, gpointer obj, gpointer data) {
    (void)m;
    (void)obj;
    queue_rebuild(data);
}

static void bookmarks_changed(GFileMonitor *m, GFile *f, GFile *o, GFileMonitorEvent e, gpointer data) {
    (void)m;
    (void)f;
    (void)o;
    (void)e;
    queue_rebuild(data);
}

static void trash_counted(GObject *src, GAsyncResult *res, gpointer data) {
    g_autoptr(GFileInfo) info = g_file_query_info_finish(G_FILE(src), res, NULL);
    if (!info) return;
    Sidebar *sb = data;
    gboolean full = g_file_info_get_attribute_uint32(info, G_FILE_ATTRIBUTE_TRASH_ITEM_COUNT) > 0;
    if (full != sb->trash_full) {
        sb->trash_full = full;
        queue_rebuild(sb);
    }
}

static void count_trash(Sidebar *sb) {
    g_autoptr(GFile) trash = g_file_new_for_uri("trash:///");
    g_file_query_info_async(trash, G_FILE_ATTRIBUTE_TRASH_ITEM_COUNT, 0, G_PRIORITY_LOW, NULL, trash_counted, sb);
}

static void trash_changed(GFileMonitor *m, GFile *f, GFile *o, GFileMonitorEvent e, gpointer data) {
    (void)m;
    (void)f;
    (void)o;
    (void)e;
    count_trash(data);
}

/* ---- opening ---- */
static void volume_mounted(GObject *src, GAsyncResult *res, gpointer data) {
    Sidebar *sb = data;
    g_autoptr(GError) error = NULL;
    if (!g_volume_mount_finish(G_VOLUME(src), res, &error)) {
        if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_FAILED_HANDLED))
            ops_show_error(sb->window, "The volume could not be opened", error);
        return;
    }
    g_autoptr(GMount) m = g_volume_get_mount(G_VOLUME(src));
    if (m) {
        g_autoptr(GFile) r = g_mount_get_root(m);
        sb->open(r, NULL, FALSE, sb->data);
    }
}

static void connected(GFile *location, gpointer data) {
    Sidebar *sb = data;
    sb->open(location, NULL, FALSE, sb->data);
}

static void open_row(Sidebar *sb, GtkListBoxRow *row, gboolean new_tab) {
    RowKind kind = (RowKind)GPOINTER_TO_INT(g_object_get_data(G_OBJECT(row), "kind"));
    GFile *loc = g_object_get_data(G_OBJECT(row), "location");
    const char *virtual_kind = g_object_get_data(G_OBJECT(row), "virtual");
    if (kind == ROW_ACTION) {
        connect_dialog_show(sb->window, connected, sb);
        sidebar_select(sb->box, sb->selected, sb->selected_virtual);
        return;
    }
    if (kind == ROW_VOLUME) {
        GVolume *v = g_object_get_data(G_OBJECT(row), "volume");
        GMountOperation *op = gtk_mount_operation_new(sb->window);
        g_volume_mount(v, G_MOUNT_MOUNT_NONE, op, NULL, volume_mounted, sb);
        g_object_unref(op);
        return;
    }
    if (loc || virtual_kind) sb->open(loc, virtual_kind, new_tab, sb->data);
}

static void row_activated(GtkListBox *box, GtkListBoxRow *row, gpointer data) {
    (void)box;
    open_row(data, row, FALSE);
}

/* ---- context menu ---- */
typedef struct {
    Sidebar *sb;
    GtkListBoxRow *row;
} RowAction;

static void menu_open_tab(GtkMenuItem *i, gpointer data) {
    (void)i;
    RowAction *ra = data;
    open_row(ra->sb, ra->row, TRUE);
}

static void menu_remove(GtkMenuItem *i, gpointer data) {
    (void)i;
    RowAction *ra = data;
    GFile *loc = g_object_get_data(G_OBJECT(ra->row), "location");
    if (loc) bookmarks_remove(loc);
    rebuild(ra->sb);
}

static void rename_response(GtkDialog *d, int response, gpointer data) {
    GFile *loc = data;
    if (response == GTK_RESPONSE_OK) {
        GtkWidget *entry = g_object_get_data(G_OBJECT(d), "entry");
        bookmarks_rename(loc, gtk_entry_get_text(GTK_ENTRY(entry)));
    }
    gtk_widget_destroy(GTK_WIDGET(d));
    g_object_unref(loc);
}

static void menu_rename(GtkMenuItem *i, gpointer data) {
    (void)i;
    RowAction *ra = data;
    GFile *loc = g_object_get_data(G_OBJECT(ra->row), "location");
    GtkWidget *d = gtk_dialog_new_with_buttons("Rename Favorite", ra->sb->window,
                                               GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT | GTK_DIALOG_USE_HEADER_BAR,
                                               "_Cancel", GTK_RESPONSE_CANCEL, "_Rename", GTK_RESPONSE_OK, NULL);
    gtk_dialog_set_default_response(GTK_DIALOG(d), GTK_RESPONSE_OK);
    GtkWidget *entry = gtk_entry_new();
    gtk_entry_set_text(GTK_ENTRY(entry), g_object_get_data(G_OBJECT(ra->row), "label"));
    gtk_entry_set_activates_default(GTK_ENTRY(entry), TRUE);
    gtk_container_set_border_width(GTK_CONTAINER(gtk_dialog_get_content_area(GTK_DIALOG(d))), 18);
    gtk_container_add(GTK_CONTAINER(gtk_dialog_get_content_area(GTK_DIALOG(d))), entry);
    g_object_set_data(G_OBJECT(d), "entry", entry);
    g_signal_connect(d, "response", G_CALLBACK(rename_response), g_object_ref(loc));
    gtk_widget_show_all(d);
}

static void menu_eject(GtkMenuItem *i, gpointer data) {
    (void)i;
    RowAction *ra = data;
    GMount *m = g_object_get_data(G_OBJECT(ra->row), "mount");
    if (m) eject_mount(ra->sb->window, m);
}

static void menu_empty_trash(GtkMenuItem *i, gpointer data) {
    (void)i;
    ops_empty_trash(((RowAction *)data)->sb->window);
}

static void menu_properties(GtkMenuItem *i, gpointer data) {
    (void)i;
    RowAction *ra = data;
    GFile *loc = g_object_get_data(G_OBJECT(ra->row), "location");
    if (!loc) return;
    GList *l = g_list_append(NULL, loc);
    props_show(ra->sb->window, l);
    g_list_free(l);
}

static void menu_item(GtkWidget *menu, const char *label, GCallback cb, RowAction *ra) {
    GtkWidget *it = gtk_menu_item_new_with_mnemonic(label);
    g_signal_connect(it, "activate", cb, ra);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), it);
}

static gboolean button_press(GtkWidget *w, GdkEventButton *ev, gpointer data) {
    (void)w;
    Sidebar *sb = data;
    GtkListBoxRow *row = gtk_list_box_get_row_at_y(GTK_LIST_BOX(sb->list), (int)ev->y);
    if (!row || ev->type != GDK_BUTTON_PRESS) return FALSE;
    RowKind kind = (RowKind)GPOINTER_TO_INT(g_object_get_data(G_OBJECT(row), "kind"));
    if (kind == ROW_HEADING) return FALSE;
    if (ev->button == GDK_BUTTON_MIDDLE) {
        open_row(sb, row, TRUE);
        return TRUE;
    }
    if (ev->button != GDK_BUTTON_SECONDARY) return FALSE;
    GtkWidget *menu = gtk_menu_new();
    RowAction *ra = g_new0(RowAction, 1);
    ra->sb = sb;
    ra->row = row;
    g_object_set_data_full(G_OBJECT(menu), "ra", ra, g_free);
    GFile *loc = g_object_get_data(G_OBJECT(row), "location");
    if (kind != ROW_ACTION && kind != ROW_VOLUME) menu_item(menu, "Open in New _Tab", G_CALLBACK(menu_open_tab), ra);
    if (kind == ROW_BOOKMARK) {
        menu_item(menu, "_Rename…", G_CALLBACK(menu_rename), ra);
        menu_item(menu, "Re_move From Sidebar", G_CALLBACK(menu_remove), ra);
    }
    if (kind == ROW_MOUNT) {
        GMount *m = g_object_get_data(G_OBJECT(row), "mount");
        if (g_mount_can_eject(m)) menu_item(menu, "_Eject", G_CALLBACK(menu_eject), ra);
        else if (g_mount_can_unmount(m)) menu_item(menu, "_Unmount", G_CALLBACK(menu_eject), ra);
    }
    if (loc && g_file_has_uri_scheme(loc, "trash")) menu_item(menu, "_Empty Trash…", G_CALLBACK(menu_empty_trash), ra);
    if (loc && kind != ROW_ACTION && !g_file_has_uri_scheme(loc, "trash") && !g_file_has_uri_scheme(loc, "network"))
        menu_item(menu, "_Properties", G_CALLBACK(menu_properties), ra);
    gtk_widget_show_all(menu);
    gtk_menu_attach_to_widget(GTK_MENU(menu), sb->list, NULL);
    gtk_menu_popup_at_pointer(GTK_MENU(menu), (GdkEvent *)ev);
    return TRUE;
}

/* ---- dropping ---- */
static GtkListBoxRow *drop_row;

static GtkListBoxRow *target_row(Sidebar *sb, int y) {
    GtkListBoxRow *row = gtk_list_box_get_row_at_y(GTK_LIST_BOX(sb->list), y);
    if (!row) return NULL;
    RowKind kind = (RowKind)GPOINTER_TO_INT(g_object_get_data(G_OBJECT(row), "kind"));
    if (kind == ROW_PLACE || kind == ROW_BOOKMARK || kind == ROW_MOUNT) {
        GFile *loc = g_object_get_data(G_OBJECT(row), "location");
        if (loc && !g_file_has_uri_scheme(loc, "network")) return row;
    }
    return NULL;
}

static void set_drop_row(GtkListBoxRow *row) {
    if (drop_row) gtk_style_context_remove_class(gtk_widget_get_style_context(GTK_WIDGET(drop_row)), "drop-target");
    drop_row = row;
    if (row) gtk_style_context_add_class(gtk_widget_get_style_context(GTK_WIDGET(row)), "drop-target");
}

static gboolean drag_motion(GtkWidget *w, GdkDragContext *ctx, int x, int y, guint time, gpointer data) {
    (void)w;
    (void)x;
    Sidebar *sb = data;
    GtkListBoxRow *row = target_row(sb, y);
    set_drop_row(row);
    if (row) {
        GFile *loc = g_object_get_data(G_OBJECT(row), "location");
        gboolean is_trash = g_file_has_uri_scheme(loc, "trash");
        GdkDragAction act = is_trash ? GDK_ACTION_MOVE : gdk_drag_context_get_suggested_action(ctx);
        if (!(gdk_drag_context_get_actions(ctx) & act)) act = GDK_ACTION_COPY;
        gdk_drag_status(ctx, act, time);
    } else {
        gdk_drag_status(ctx, GDK_ACTION_LINK, time); /* a new favorite */
    }
    return TRUE;
}

static void drag_leave(GtkWidget *w, GdkDragContext *ctx, guint time, gpointer data) {
    (void)w;
    (void)ctx;
    (void)time;
    (void)data;
    set_drop_row(NULL);
}

static void drag_received(GtkWidget *w, GdkDragContext *ctx, int x, int y, GtkSelectionData *sel, guint info,
                          guint time, gpointer data) {
    (void)w;
    (void)x;
    (void)info;
    Sidebar *sb = data;
    g_auto(GStrv) uris = gtk_selection_data_get_uris(sel);
    GtkListBoxRow *row = target_row(sb, y);
    set_drop_row(NULL);
    gboolean ok = uris && uris[0];
    if (ok && row) {
        GFile *loc = g_object_get_data(G_OBJECT(row), "location");
        GList *files = NULL;
        for (char **u = uris; *u; u++) files = g_list_append(files, g_file_new_for_uri(*u));
        if (g_file_has_uri_scheme(loc, "trash")) ops_trash(sb->window, files);
        else {
            /* the same rule as in the views: move on the same disk, copy elsewhere, Ctrl copies, Shift moves */
            GdkDragAction act = tab_drop_action(loc, files, ctx);
            if (act == GDK_ACTION_ASK || act == 0) act = gdk_drag_context_get_selected_action(ctx);
            if (act == GDK_ACTION_LINK) ops_copy(sb->window, files, loc, OP_LINK, NULL, NULL);
            else if (act) ops_copy(sb->window, files, loc, act == GDK_ACTION_MOVE ? OP_MOVE : OP_COPY, NULL, NULL);
        }
        g_list_free_full(files, g_object_unref);
    } else if (ok) {
        for (char **u = uris; *u; u++) {
            g_autoptr(GFile) f = g_file_new_for_uri(*u);
            if (g_file_query_file_type(f, G_FILE_QUERY_INFO_NONE, NULL) == G_FILE_TYPE_DIRECTORY) bookmarks_add(f);
        }
        rebuild(sb);
    }
    gtk_drag_finish(ctx, ok, FALSE, time);
}

/* ---- public ---- */
void sidebar_select(GtkWidget *sidebar, GFile *location, const char *virtual_kind) {
    Sidebar *sb = g_object_get_data(G_OBJECT(sidebar), "sidebar");
    if (!sb) return;
    if (location != sb->selected) g_set_object(&sb->selected, location);
    if (virtual_kind != sb->selected_virtual) {
        g_free(sb->selected_virtual);
        sb->selected_virtual = g_strdup(virtual_kind);
    }
    GList *rows = gtk_container_get_children(GTK_CONTAINER(sb->list));
    GtkListBoxRow *hit = NULL;
    for (GList *l = rows; l && !hit; l = l->next) {
        GFile *loc = g_object_get_data(l->data, "location");
        const char *v = g_object_get_data(l->data, "virtual");
        RowKind kind = (RowKind)GPOINTER_TO_INT(g_object_get_data(l->data, "kind"));
        if (kind == ROW_ACTION) continue;
        if ((virtual_kind && v && g_str_equal(v, virtual_kind)) ||
            (!virtual_kind && location && loc && g_file_equal(loc, location)))
            hit = l->data;
    }
    g_list_free(rows);
    if (hit) gtk_list_box_select_row(GTK_LIST_BOX(sb->list), hit);
    else gtk_list_box_unselect_all(GTK_LIST_BOX(sb->list));
}

static void sidebar_free(gpointer data) {
    Sidebar *sb = data;
    if (sb->rebuild_id) g_source_remove(sb->rebuild_id);
    g_signal_handlers_disconnect_by_data(sb->monitor, sb);
    g_object_unref(sb->monitor);
    if (sb->bookmarks) {
        g_signal_handlers_disconnect_by_data(sb->bookmarks, sb);
        g_object_unref(sb->bookmarks);
    }
    if (sb->trash) {
        g_signal_handlers_disconnect_by_data(sb->trash, sb);
        g_object_unref(sb->trash);
    }
    g_clear_object(&sb->selected);
    g_free(sb->selected_virtual);
    g_free(sb);
}

GtkWidget *sidebar_new(GtkWindow *window, SidebarOpenFn open, gpointer data) {
    Sidebar *sb = g_new0(Sidebar, 1);
    sb->window = window;
    sb->open = open;
    sb->data = data;
    sb->box = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(sb->box), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_style_context_add_class(gtk_widget_get_style_context(sb->box), "files-sidebar");
    gtk_widget_set_size_request(sb->box, 150, -1);
    sb->list = gtk_list_box_new();
    gtk_widget_set_margin_top(sb->list, 6);
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(sb->list), GTK_SELECTION_SINGLE);
    gtk_list_box_set_activate_on_single_click(GTK_LIST_BOX(sb->list), TRUE);
    g_signal_connect(sb->list, "row-activated", G_CALLBACK(row_activated), sb);
    g_signal_connect(sb->list, "button-press-event", G_CALLBACK(button_press), sb);
    static const GtkTargetEntry t[] = {{"text/uri-list", 0, 0}};
    gtk_drag_dest_set(sb->list, GTK_DEST_DEFAULT_DROP, t, 1, GDK_ACTION_COPY | GDK_ACTION_MOVE | GDK_ACTION_LINK);
    g_signal_connect(sb->list, "drag-motion", G_CALLBACK(drag_motion), sb);
    g_signal_connect(sb->list, "drag-leave", G_CALLBACK(drag_leave), sb);
    g_signal_connect(sb->list, "drag-data-received", G_CALLBACK(drag_received), sb);
    gtk_container_add(GTK_CONTAINER(sb->box), sb->list);
    g_object_set_data_full(G_OBJECT(sb->box), "sidebar", sb, sidebar_free);

    sb->monitor = g_volume_monitor_get();
    const char *sigs[] = {"volume-added", "volume-removed", "volume-changed", "mount-added", "mount-removed",
                          "mount-changed", "drive-connected", "drive-disconnected"};
    for (guint i = 0; i < G_N_ELEMENTS(sigs); i++) g_signal_connect(sb->monitor, sigs[i], G_CALLBACK(volumes_changed), sb);
    sb->bookmarks = bookmarks_monitor();
    if (sb->bookmarks) g_signal_connect(sb->bookmarks, "changed", G_CALLBACK(bookmarks_changed), sb);
    g_autoptr(GFile) trash = g_file_new_for_uri("trash:///");
    sb->trash = g_file_monitor_directory(trash, G_FILE_MONITOR_NONE, NULL, NULL);
    if (sb->trash) g_signal_connect(sb->trash, "changed", G_CALLBACK(trash_changed), sb);
    count_trash(sb);
    rebuild(sb);
    return sb->box;
}

void sidebar_drop_files(GtkWidget *sidebar) { (void)sidebar; }
