// A Stillo Files window: title bar with history, path and view switcher, the sidebar, tabs, the content views,
// a status bar, and every action of the menus and shortcuts.
#include "window.h"
#include <gio/gdesktopappinfo.h>
#include <string.h>

static GList *windows;

static void tab_load(Tab *tab);
static void update_header(FilesWindow *win);
static void update_actions(FilesWindow *win);
static void tab_close(Tab *tab);
static void switch_tab(FilesWindow *win, Tab *tab);
static void stop_search(Tab *tab, gboolean clear_entry);

GtkWindow *files_window_gtk(FilesWindow *win) { return GTK_WINDOW(win->window); }
GtkWidget *files_window_overlay(FilesWindow *win) { return win->overlay; }
GFile *files_window_location(FilesWindow *win) { return win->current ? win->current->location : NULL; }

FilesWindow *files_window_for(GtkWidget *widget) {
    GtkWidget *top = gtk_widget_get_toplevel(widget);
    for (GList *l = windows; l; l = l->next)
        if (((FilesWindow *)l->data)->window == top) return l->data;
    return NULL;
}

static void loc_free(Loc *loc) {
    g_clear_object(&loc->location);
    g_free(loc->virtual_kind);
    g_free(loc);
}

static Loc *loc_new(GFile *f, const char *v) {
    Loc *loc = g_new0(Loc, 1);
    loc->location = f ? g_object_ref(f) : NULL;
    loc->virtual_kind = g_strdup(v);
    return loc;
}

Dir *tab_shown(Tab *tab) {
    if (tab->query && tab->search_dir) return tab->search_dir;
    if (tab->mode == VIEW_COLUMNS && tab->cols && tab->cols->len) {
        for (guint i = 0; i < tab->cols->len; i++) {
            Column *c = tab->cols->pdata[i];
            if (c->tree == tab->active) return c->dir;
        }
        return ((Column *)tab->cols->pdata[tab->cols->len - 1])->dir;
    }
    return tab->dir;
}

GList *tab_selection(Tab *tab, GList **infos) {
    GList *files = NULL;
    if (infos) *infos = NULL;
    GtkWidget *view = tab->active;
    GtkTreeModel *model = view_model(view);
    if (!model) return NULL;
    GList *paths = view_selected_paths(view);
    for (GList *l = paths; l; l = l->next) {
        GtkTreeIter iter;
        if (!gtk_tree_model_get_iter(model, &iter, l->data)) continue;
        GFile *file = NULL;
        GFileInfo *info = NULL;
        gtk_tree_model_get(model, &iter, COL_FILE, &file, COL_INFO, &info, -1);
        files = g_list_append(files, file);
        if (infos) *infos = g_list_append(*infos, info);
        else g_clear_object(&info);
    }
    g_list_free_full(paths, (GDestroyNotify)gtk_tree_path_free);
    return files;
}

GList *files_window_selection(FilesWindow *win, GList **infos) {
    return win->current ? tab_selection(win->current, infos) : NULL;
}

GFile *tab_folder(Tab *tab) {
    if (tab->virtual_kind || tab->query) return NULL;
    Dir *d = tab_shown(tab);
    GFile *loc = d ? dir_location(d) : tab->location;
    if (loc && (g_file_has_uri_scheme(loc, "trash") || g_file_has_uri_scheme(loc, "recent") ||
                g_file_has_uri_scheme(loc, "network") || g_file_has_uri_scheme(loc, "computer")))
        return NULL;
    return loc;
}

static gboolean in_trash(Tab *tab) { return tab->location && g_file_has_uri_scheme(tab->location, "trash"); }

/* ---- display names of locations ---- */
static char *location_name(GFile *loc, const char *virtual_kind) {
    if (virtual_kind) return g_strdup(g_str_equal(virtual_kind, "recent") ? "Recent" : "Starred");
    if (!loc) return g_strdup("");
    g_autoptr(GFile) home = g_file_new_for_path(g_get_home_dir());
    if (g_file_equal(loc, home)) return g_strdup("Home");
    if (g_file_has_uri_scheme(loc, "trash")) {
        g_autofree char *p = g_file_get_path(loc);
        g_autofree char *u = g_file_get_uri(loc);
        if (g_str_equal(u, "trash:///")) return g_strdup("Trash");
    }
    if (g_file_has_uri_scheme(loc, "network")) return g_strdup("Network");
    if (!g_file_is_native(loc)) {
        /* the top of a server: its mount name ("mathias on nas"), not "/ on nas" */
        g_autoptr(GMount) mount = g_file_find_enclosing_mount(loc, NULL, NULL);
        g_autoptr(GFile) root = mount ? g_mount_get_root(mount) : NULL;
        if (root && g_file_equal(root, loc)) return g_mount_get_name(mount);
    }
    g_autoptr(GFileInfo) info = g_file_query_info(loc, G_FILE_ATTRIBUTE_STANDARD_DISPLAY_NAME, 0, NULL, NULL);
    if (info && g_file_info_get_display_name(info)) {
        const char *n = g_file_info_get_display_name(info);
        if (g_str_equal(n, "/")) return g_strdup("Computer");
        return g_strdup(n);
    }
    char *base = g_file_get_basename(loc);
    return base ? base : g_file_get_uri(loc);
}

/* ---- path bar ---- */
static void crumb_clicked(GtkButton *b, gpointer data) {
    FilesWindow *win = data;
    GFile *f = g_object_get_data(G_OBJECT(b), "file");
    if (f && win->current) tab_navigate(win->current, f, NULL, TRUE);
}

static gboolean crumb_drag_motion(GtkWidget *w, GdkDragContext *ctx, int x, int y, guint time, gpointer data) {
    (void)x;
    (void)y;
    (void)data;
    GFile *f = g_object_get_data(G_OBJECT(w), "file");
    gtk_style_context_add_class(gtk_widget_get_style_context(w), "drop-target");
    gdk_drag_status(ctx, tab_drop_action(f, NULL, ctx), time);
    return TRUE;
}

static void crumb_drag_leave(GtkWidget *w, GdkDragContext *ctx, guint time, gpointer data) {
    (void)ctx;
    (void)time;
    (void)data;
    gtk_style_context_remove_class(gtk_widget_get_style_context(w), "drop-target");
}

static void crumb_drag_received(GtkWidget *w, GdkDragContext *ctx, int x, int y, GtkSelectionData *sel, guint info,
                                guint time, gpointer data) {
    (void)x;
    (void)y;
    (void)info;
    FilesWindow *win = data;
    g_auto(GStrv) uris = gtk_selection_data_get_uris(sel);
    GList *files = uris_to_files(uris);
    GFile *f = g_object_get_data(G_OBJECT(w), "file");
    GdkDragAction act = files ? tab_drop_action(f, files, ctx) : 0;
    if (files && act && win->current) tab_drop(win->current, f, files, act);
    gtk_drag_finish(ctx, files != NULL, FALSE, time);
    g_list_free_full(files, g_object_unref);
}

static void rebuild_path_bar(FilesWindow *win) {
    GList *children = gtk_container_get_children(GTK_CONTAINER(win->path_bar));
    for (GList *l = children; l; l = l->next) gtk_widget_destroy(l->data);
    g_list_free(children);
    Tab *tab = win->current;
    if (!tab) return;
    GList *chain = NULL;
    if (tab->query) {
        g_autofree char *where = location_name(tab->location, tab->virtual_kind);
        g_autofree char *t = g_strdup_printf("Searching “%s”", where);
        GtkWidget *l = gtk_label_new(t);
        gtk_style_context_add_class(gtk_widget_get_style_context(l), "files-title");
        gtk_container_add(GTK_CONTAINER(win->path_bar), l);
        gtk_widget_show_all(win->path_bar);
        return;
    }
    if (tab->virtual_kind) {
        g_autofree char *t = location_name(NULL, tab->virtual_kind);
        GtkWidget *l = gtk_label_new(t);
        gtk_style_context_add_class(gtk_widget_get_style_context(l), "files-title");
        gtk_widget_set_margin_start(l, 6);
        gtk_container_add(GTK_CONTAINER(win->path_bar), l);
        gtk_widget_show_all(win->path_bar);
        return;
    }
    g_autoptr(GFile) home = g_file_new_for_path(g_get_home_dir());
    g_autoptr(GMount) mount = g_file_find_enclosing_mount(tab->location, NULL, NULL);
    g_autoptr(GFile) mroot = mount ? g_mount_get_root(mount) : NULL;
    GFile *f = g_object_ref(tab->location);
    while (f) {
        chain = g_list_prepend(chain, f);
        if (g_file_equal(f, home) || (mroot && g_file_equal(f, mroot) && !g_file_has_prefix(home, f))) break;
        f = g_file_get_parent(f);
    }
    int n = (int)g_list_length(chain), i = 0;
    for (GList *l = chain; l; l = l->next, i++) {
        if (n > 5 && i > 0 && i < n - 4) {
            if (i == 1) {
                GtkWidget *dots = gtk_label_new("…");
                gtk_style_context_add_class(gtk_widget_get_style_context(dots), "sep");
                gtk_container_add(GTK_CONTAINER(win->path_bar), dots);
                GtkWidget *sep = gtk_image_new_from_icon_name("go-next-symbolic", GTK_ICON_SIZE_MENU);
                gtk_style_context_add_class(gtk_widget_get_style_context(sep), "sep");
                gtk_container_add(GTK_CONTAINER(win->path_bar), sep);
            }
            continue;
        }
        g_autofree char *name = location_name(l->data, NULL);
        GtkWidget *b = gtk_button_new();
        GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 5);
        if (i == 0) {
            const char *icon = g_file_equal(l->data, home) ? "user-home-symbolic"
                             : mount ? "drive-harddisk-symbolic" : "drive-harddisk-system-symbolic";
            if (g_file_has_uri_scheme(l->data, "trash")) icon = "user-trash-symbolic";
            else if (!g_file_is_native(l->data)) icon = "folder-remote-symbolic";
            gtk_container_add(GTK_CONTAINER(box), gtk_image_new_from_icon_name(icon, GTK_ICON_SIZE_MENU));
        }
        GtkWidget *label = gtk_label_new(name);
        gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_MIDDLE);
        gtk_label_set_max_width_chars(GTK_LABEL(label), l->next ? 18 : 32);
        gtk_container_add(GTK_CONTAINER(box), label);
        gtk_container_add(GTK_CONTAINER(b), box);
        g_object_set_data_full(G_OBJECT(b), "file", g_object_ref(l->data), g_object_unref);
        if (!l->next) gtk_style_context_add_class(gtk_widget_get_style_context(b), "current");
        g_signal_connect(b, "clicked", G_CALLBACK(crumb_clicked), win);
        static const GtkTargetEntry t[] = {{"text/uri-list", 0, 0}};
        gtk_drag_dest_set(b, GTK_DEST_DEFAULT_DROP, t, 1, GDK_ACTION_COPY | GDK_ACTION_MOVE | GDK_ACTION_LINK);
        g_signal_connect(b, "drag-motion", G_CALLBACK(crumb_drag_motion), win);
        g_signal_connect(b, "drag-leave", G_CALLBACK(crumb_drag_leave), win);
        g_signal_connect(b, "drag-data-received", G_CALLBACK(crumb_drag_received), win);
        gtk_container_add(GTK_CONTAINER(win->path_bar), b);
        if (l->next) {
            GtkWidget *sep = gtk_image_new_from_icon_name("go-next-symbolic", GTK_ICON_SIZE_MENU);
            gtk_style_context_add_class(gtk_widget_get_style_context(sep), "sep");
            gtk_container_add(GTK_CONTAINER(win->path_bar), sep);
        }
    }
    g_list_free_full(chain, g_object_unref);
    gtk_widget_show_all(win->path_bar);
}

static void show_location_entry(FilesWindow *win, gboolean on) {
    if (on && win->current) {
        g_autofree char *text = NULL;
        if (win->current->location && !win->current->virtual_kind) {
            text = g_file_get_parse_name(win->current->location);
            const char *home = g_get_home_dir();
            if (g_str_has_prefix(text, home) && (text[strlen(home)] == '/' || !text[strlen(home)])) {
                char *t = g_strconcat("~", text + strlen(home), NULL);
                g_free(text);
                text = t;
            }
        }
        gtk_entry_set_text(GTK_ENTRY(win->location_entry), text ? text : "");
        gtk_stack_set_visible_child_name(GTK_STACK(win->path_stack), "entry");
        gtk_widget_grab_focus(win->location_entry);
    } else {
        gtk_stack_set_visible_child_name(GTK_STACK(win->path_stack), "crumbs");
    }
}

static void location_activate(GtkEntry *entry, gpointer data) {
    FilesWindow *win = data;
    const char *text = gtk_entry_get_text(entry);
    g_autofree char *expanded = NULL;
    if (text[0] == '~') expanded = g_strconcat(g_get_home_dir(), text + 1, NULL);
    GFile *f = g_file_parse_name(expanded ? expanded : text);
    show_location_entry(win, FALSE);
    if (win->current) tab_navigate(win->current, f, NULL, TRUE);
    g_object_unref(f);
    view_focus(win->current);
}

static gboolean location_key(GtkWidget *w, GdkEventKey *ev, gpointer data) {
    (void)w;
    if (ev->keyval != GDK_KEY_Escape) return FALSE;
    show_location_entry(data, FALSE);
    view_focus(((FilesWindow *)data)->current);
    return TRUE;
}

static gboolean location_focus_out(GtkWidget *w, GdkEvent *ev, gpointer data) {
    (void)w;
    (void)ev;
    show_location_entry(data, FALSE);
    return FALSE;
}

static gboolean path_bar_click(GtkWidget *w, GdkEventButton *ev, gpointer data) {
    (void)w;
    if (ev->type == GDK_BUTTON_PRESS && ev->button == GDK_BUTTON_PRIMARY) show_location_entry(data, TRUE);
    return FALSE;
}

/* ---- status bar ---- */
static void free_space_ready(GObject *src, GAsyncResult *res, gpointer data) {
    g_autoptr(GError) error = NULL;
    g_autoptr(GFileInfo) info = g_file_query_filesystem_info_finish(G_FILE(src), res, &error);
    if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) return;
    FilesWindow *win = data;
    if (info && g_file_info_has_attribute(info, G_FILE_ATTRIBUTE_FILESYSTEM_FREE)) {
        g_autofree char *free_text = g_format_size(g_file_info_get_attribute_uint64(info, G_FILE_ATTRIBUTE_FILESYSTEM_FREE));
        g_autofree char *t = g_strdup_printf("%s available", free_text);
        gtk_label_set_text(GTK_LABEL(win->status_free), t);
    } else {
        gtk_label_set_text(GTK_LABEL(win->status_free), "");
    }
}

void tab_update_status(Tab *tab) {
    FilesWindow *win = tab->win;
    if (win->current != tab) return;
    Dir *d = tab_shown(tab);
    int total = d ? gtk_tree_model_iter_n_children(GTK_TREE_MODEL(dir_store(d)), NULL) : 0;
    GList *infos = NULL;
    GList *files = tab_selection(tab, &infos);
    int n = (int)g_list_length(files);
    gint64 bytes = 0;
    int dirs = 0;
    for (GList *l = infos; l; l = l->next) {
        if (g_file_info_get_file_type(l->data) == G_FILE_TYPE_DIRECTORY) dirs++;
        else bytes += g_file_info_get_size(l->data);
    }
    g_autofree char *text = NULL;
    if (tab->query && tab->search_running) text = g_strdup_printf("Searching… %d found", total);
    else if (n == 0) text = g_strdup_printf(total == 1 ? "%d item" : "%d items", total);
    else if (dirs == n) text = g_strdup_printf("%d of %d selected", n, total);
    else {
        g_autofree char *size = g_format_size((guint64)bytes);
        text = g_strdup_printf("%d of %d selected, %s", n, total, size);
    }
    if (tab->query && tab->search_truncated && !tab->search_running) {
        char *t = g_strconcat(text, " (showing the first matches)", NULL);
        g_free(text);
        text = t;
    }
    gtk_label_set_text(GTK_LABEL(win->status_label), text);
    g_list_free_full(files, g_object_unref);
    g_list_free_full(infos, g_object_unref);
}

static void update_free_space(FilesWindow *win) {
    if (win->free_cancel) g_cancellable_cancel(win->free_cancel);
    g_clear_object(&win->free_cancel);
    gtk_label_set_text(GTK_LABEL(win->status_free), "");
    GFile *loc = win->current ? tab_folder(win->current) : NULL;
    if (!loc) return;
    win->free_cancel = g_cancellable_new();
    g_file_query_filesystem_info_async(loc, G_FILE_ATTRIBUTE_FILESYSTEM_FREE, G_PRIORITY_LOW, win->free_cancel,
                                       free_space_ready, win);
}

/* ---- empty states and banners ---- */
static void update_empty(Tab *tab) {
    Dir *d = tab_shown(tab);
    int total = d ? gtk_tree_model_iter_n_children(GTK_TREE_MODEL(dir_store(d)), NULL) : 0;
    const char *title = NULL, *detail = NULL, *icon = "folder-symbolic";
    if (tab->error) {
        title = g_error_matches(tab->error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED) ? "No Permission"
              : g_error_matches(tab->error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND) ? "Folder Not Found"
              : "This Location Could Not Be Opened";
        detail = tab->error->message;
        icon = "dialog-warning-symbolic";
    } else if (total == 0 && d && !dir_loading(d) && tab->mode != VIEW_COLUMNS) {
        if (tab->query && !tab->search_running) {
            title = "No Results";
            detail = "Try other words, or search in Home.";
            icon = "edit-find-symbolic";
        } else if (tab->query) {
        } else if (in_trash(tab)) {
            title = "Trash Is Empty";
            icon = "user-trash-symbolic";
        } else if (tab->virtual_kind && g_str_equal(tab->virtual_kind, "starred")) {
            title = "No Starred Files";
            detail = "Star files and folders from their menu to find them here.";
            icon = "starred-symbolic";
        } else if (tab->virtual_kind) {
            title = "No Recent Files";
            icon = "document-open-recent-symbolic";
        } else {
            title = "Folder Is Empty";
        }
    }
    gtk_widget_set_visible(tab->empty, title != NULL);
    if (title) {
        gtk_label_set_text(GTK_LABEL(tab->empty_title), title);
        gtk_label_set_text(GTK_LABEL(tab->empty_detail), detail ? detail : "");
        gtk_widget_set_visible(tab->empty_detail, detail != NULL);
        GtkWidget *img = g_object_get_data(G_OBJECT(tab->empty), "icon");
        gtk_image_set_from_icon_name(GTK_IMAGE(img), icon, GTK_ICON_SIZE_DIALOG);
    }
    gboolean trash = in_trash(tab) && total > 0 && !tab->query;
    gtk_widget_set_visible(tab->banner, trash);
    if (trash) {
        gtk_label_set_text(GTK_LABEL(tab->banner_label), "Items in the Trash can be restored or deleted permanently.");
        gtk_button_set_label(GTK_BUTTON(tab->banner_button), "Empty…");
    }
}

static void store_changed(GtkTreeModel *model, GtkTreePath *path, GtkTreeIter *iter, gpointer data) {
    (void)model;
    (void)path;
    (void)iter;
    Tab *tab = data;
    update_empty(tab);
    tab_update_status(tab);
}

static void store_deleted(GtkTreeModel *model, GtkTreePath *path, gpointer data) {
    store_changed(model, path, NULL, data);
}

static void watch_store(Tab *tab, Dir *dir) {
    g_signal_connect(dir_store(dir), "row-inserted", G_CALLBACK(store_changed), tab);
    g_signal_connect(dir_store(dir), "row-deleted", G_CALLBACK(store_deleted), tab);
}

/* ---- loading and navigating ---- */
static void mounted(GFile *location, const GError *error, gpointer data) {
    Tab *tab = data;
    if (error) {
        g_clear_error(&tab->error);
        tab->error = g_error_copy(error);
        update_empty(tab);
        return;
    }
    if (tab->location && g_file_equal(location, tab->location)) tab_load(tab);
}

static void loaded(Dir *dir, const GError *error, gpointer data) {
    Tab *tab = data;
    if (dir != tab->dir) return;
    g_clear_error(&tab->error);
    if (error && g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NOT_MOUNTED) &&
        !g_object_get_data(G_OBJECT(tab->location), "stillo-mount-tried")) {
        g_object_set_data(G_OBJECT(tab->location), "stillo-mount-tried", GINT_TO_POINTER(1));
        mount_location(GTK_WINDOW(tab->win->window), tab->location, mounted, tab);
        return;
    }
    if (error) tab->error = g_error_copy(error);
    if (tab->pending_select) view_select_files(tab, tab->pending_select);
    update_empty(tab);
    tab_update_status(tab);
}

static void tab_load(Tab *tab) {
    g_clear_error(&tab->error);
    if (tab->dir) {
        g_signal_handlers_disconnect_by_data(dir_store(tab->dir), tab);
        dir_free(tab->dir);
    }
    tab->dir = tab->virtual_kind ? dir_new_virtual(tab->virtual_kind) : dir_new(tab->location, tab->win->show_hidden);
    dir_set_sort(tab->dir, tab->virtual_kind && g_str_equal(tab->virtual_kind, "recent") ? SORT_MTIME : tab->win->sort_key,
                 tab->virtual_kind && g_str_equal(tab->virtual_kind, "recent") ? TRUE : tab->win->sort_desc);
    watch_store(tab, tab->dir);
    if (tab->mode == VIEW_COLUMNS && !tab->virtual_kind) view_columns_reset(tab);
    view_set_mode(tab, tab->mode);
    dir_load(tab->dir, loaded, tab);
    update_empty(tab);
}

static void update_tab_label(Tab *tab) {
    g_autofree char *name = tab->query ? g_strdup_printf("Search: %s", tab->query)
                                       : location_name(tab->location, tab->virtual_kind);
    gtk_label_set_text(GTK_LABEL(tab->tab_label), name);
    if (tab->win->current == tab) {
        gtk_window_set_title(GTK_WINDOW(tab->win->window), name);
    }
}

void tab_navigate(Tab *tab, GFile *location, const char *virtual_kind, gboolean record) {
    if (tab->query) stop_search(tab, TRUE);
    gboolean same = ((!location && !tab->location) || (location && tab->location && g_file_equal(location, tab->location))) &&
                    g_strcmp0(virtual_kind, tab->virtual_kind) == 0;
    if (same && tab->dir) {
        if (tab->mode == VIEW_COLUMNS) view_columns_reset(tab), view_attach(tab);
        return;
    }
    if (record && (tab->location || tab->virtual_kind)) {
        tab->back = g_list_prepend(tab->back, loc_new(tab->location, tab->virtual_kind));
        g_list_free_full(tab->forward, (GDestroyNotify)loc_free);
        tab->forward = NULL;
    }
    /* Going up selects the folder we came from, as Finder does. */
    g_list_free_full(tab->pending_select, g_object_unref);
    tab->pending_select = NULL;
    if (tab->location && location && g_file_has_prefix(tab->location, location)) {
        GFile *child = g_object_ref(tab->location);
        GFile *parent;
        while ((parent = g_file_get_parent(child)) && !g_file_equal(parent, location)) {
            g_object_unref(child);
            child = parent;
        }
        g_clear_object(&parent);
        tab->pending_select = g_list_append(NULL, child);
    }
    g_set_object(&tab->location, location);
    g_free(tab->virtual_kind);
    tab->virtual_kind = g_strdup(virtual_kind);
    tab_load(tab);
    update_tab_label(tab);
    if (tab->win->current == tab) {
        update_header(tab->win);
        update_free_space(tab->win);
        sidebar_select(tab->win->sidebar, location, virtual_kind);
    }
    view_focus(tab);
}

static void go_history(Tab *tab, gboolean back) {
    GList **from = back ? &tab->back : &tab->forward, **to = back ? &tab->forward : &tab->back;
    if (!*from) return;
    Loc *loc = (*from)->data;
    *from = g_list_delete_link(*from, *from);
    *to = g_list_prepend(*to, loc_new(tab->location, tab->virtual_kind));
    tab_navigate(tab, loc->location, loc->virtual_kind, FALSE);
    loc_free(loc);
}

/* ---- search ---- */
static void search_hit(GFile *file, GFileInfo *info, gpointer data) {
    Tab *tab = data;
    if (tab->search_dir) dir_add_info(tab->search_dir, file, info);
}

static void search_done(gboolean truncated, gpointer data) {
    Tab *tab = data;
    tab->search = NULL;
    tab->search_running = FALSE;
    tab->search_truncated = truncated;
    update_empty(tab);
    tab_update_status(tab);
}

static void stop_search(Tab *tab, gboolean clear_entry) {
    if (tab->search) search_cancel(tab->search);
    tab->search = NULL;
    tab->search_running = FALSE;
    g_clear_pointer(&tab->query, g_free);
    if (tab->search_dir) {
        g_signal_handlers_disconnect_by_data(dir_store(tab->search_dir), tab);
        dir_free(tab->search_dir);
        tab->search_dir = NULL;
    }
    if (tab->search_timeout) g_source_remove(tab->search_timeout);
    tab->search_timeout = 0;
    FilesWindow *win = tab->win;
    if (clear_entry && win->current == tab) {
        g_signal_handlers_block_matched(win->search_entry, G_SIGNAL_MATCH_DATA, 0, 0, NULL, NULL, win);
        gtk_entry_set_text(GTK_ENTRY(win->search_entry), "");
        g_signal_handlers_unblock_matched(win->search_entry, G_SIGNAL_MATCH_DATA, 0, 0, NULL, NULL, win);
    }
    if (tab->mode == VIEW_COLUMNS) view_columns_reset(tab);
    view_set_mode(tab, GPOINTER_TO_INT(g_object_get_data(G_OBJECT(tab->stack), "mode-before-search")) - 1 >= 0
                           ? (ViewMode)(GPOINTER_TO_INT(g_object_get_data(G_OBJECT(tab->stack), "mode-before-search")) - 1)
                           : tab->mode);
    g_object_set_data(G_OBJECT(tab->stack), "mode-before-search", NULL);
    update_empty(tab);
    update_tab_label(tab);
    if (win->current == tab) {
        update_header(win);
        tab_update_status(tab);
    }
}

static gboolean run_search(gpointer data) {
    Tab *tab = data;
    tab->search_timeout = 0;
    FilesWindow *win = tab->win;
    const char *text = gtk_entry_get_text(GTK_ENTRY(win->search_entry));
    g_autofree char *query = g_strstrip(g_strdup(text));
    if (!*query) {
        if (tab->query) stop_search(tab, FALSE);
        return G_SOURCE_REMOVE;
    }
    if (tab->search) search_cancel(tab->search);
    if (!tab->query) g_object_set_data(G_OBJECT(tab->stack), "mode-before-search", GINT_TO_POINTER(tab->mode + 1));
    g_free(tab->query);
    tab->query = g_strdup(query);
    if (!tab->search_dir) {
        tab->search_dir = dir_new_virtual("search");
        dir_set_sort(tab->search_dir, SORT_NAME, FALSE);
        watch_store(tab, tab->search_dir);
    }
    dir_clear(tab->search_dir);
    /* Results show as a list, with the Location column saying where each one is; the view comes back after. */
    if (tab->mode != VIEW_LIST) view_set_mode(tab, VIEW_LIST);
    else view_attach(tab);
    GFile *root = tab->location;
    g_autoptr(GFile) home = g_file_new_for_path(g_get_home_dir());
    GtkWidget *everywhere = g_object_get_data(G_OBJECT(win->search_revealer), "home");
    if (!root || tab->virtual_kind || gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(everywhere))) root = home;
    tab->search_running = TRUE;
    tab->search_truncated = FALSE;
    tab->search = search_start(root, query, win->show_hidden, search_hit, search_done, tab);
    update_tab_label(tab);
    update_header(win);
    update_empty(tab);
    tab_update_status(tab);
    return G_SOURCE_REMOVE;
}

static void search_changed(GtkEditable *e, gpointer data) {
    (void)e;
    FilesWindow *win = data;
    Tab *tab = win->current;
    if (!tab) return;
    if (tab->search_timeout) g_source_remove(tab->search_timeout);
    tab->search_timeout = g_timeout_add(280, run_search, tab);
}

static void search_scope_toggled(GtkToggleButton *b, gpointer data) {
    (void)b;
    search_changed(NULL, data);
}

static gboolean search_key(GtkWidget *w, GdkEventKey *ev, gpointer data) {
    (void)w;
    FilesWindow *win = data;
    if (ev->keyval == GDK_KEY_Escape) {
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(win->search_button), FALSE);
        return TRUE;
    }
    if (ev->keyval == GDK_KEY_Down || ev->keyval == GDK_KEY_Return) {
        view_focus(win->current);
        return ev->keyval == GDK_KEY_Down;
    }
    return FALSE;
}

static void search_toggled(GtkToggleButton *b, gpointer data) {
    FilesWindow *win = data;
    gboolean on = gtk_toggle_button_get_active(b);
    gtk_revealer_set_reveal_child(GTK_REVEALER(win->search_revealer), on);
    if (on) {
        gtk_widget_grab_focus(win->search_entry);
    } else if (win->current) {
        if (win->current->query) stop_search(win->current, TRUE);
        view_focus(win->current);
    }
}

/* ---- header ---- */
static void update_header(FilesWindow *win) {
    Tab *tab = win->current;
    if (!tab) return;
    gtk_widget_set_sensitive(win->back, tab->back != NULL);
    gtk_widget_set_sensitive(win->forward, tab->forward != NULL);
    rebuild_path_bar(win);
    win->updating_view_buttons = TRUE;
    for (int i = 0; i < 3; i++) {
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(win->view_buttons[i]), (int)tab->mode == i);
    }
    gtk_widget_set_sensitive(win->view_buttons[VIEW_COLUMNS], !tab->virtual_kind && !tab->query);
    win->updating_view_buttons = FALSE;
    update_tab_label(tab);
    update_actions(win);
}

static void view_button_toggled(GtkToggleButton *b, gpointer data) {
    FilesWindow *win = data;
    if (win->updating_view_buttons || !gtk_toggle_button_get_active(b)) {
        if (!win->updating_view_buttons && !gtk_toggle_button_get_active(b) && win->current &&
            win->view_buttons[win->current->mode] == GTK_WIDGET(b))
            gtk_toggle_button_set_active(b, TRUE); /* stays pressed: it is a choice of one */
        return;
    }
    for (int i = 0; i < 3; i++) {
        if (win->view_buttons[i] != GTK_WIDGET(b)) continue;
        GAction *a = g_action_map_lookup_action(G_ACTION_MAP(win->window), "view");
        static const char *const names[] = {"grid", "list", "columns"};
        /* Activate, not change_state: only activation switches the view (act_view). */
        g_action_activate(a, g_variant_new_string(names[i]));
    }
}

/* ---- tabs ---- */
static void tab_button_clicked(GtkWidget *w, GdkEventButton *ev, gpointer data) {
    (void)w;
    Tab *tab = data;
    if (ev->button == GDK_BUTTON_MIDDLE) tab_close(tab);
    else switch_tab(tab->win, tab);
}

static void tab_close_clicked(GtkButton *b, gpointer data) {
    (void)b;
    tab_close(data);
}

static void update_tab_strip(FilesWindow *win) {
    gtk_revealer_set_reveal_child(GTK_REVEALER(win->tab_revealer), win->tabs->len > 1);
    for (guint i = 0; i < win->tabs->len; i++) {
        Tab *t = win->tabs->pdata[i];
        GtkStyleContext *sc = gtk_widget_get_style_context(t->tab_button);
        if (t == win->current) gtk_style_context_add_class(sc, "current");
        else gtk_style_context_remove_class(sc, "current");
    }
}

static void switch_tab(FilesWindow *win, Tab *tab) {
    if (preview_is_open(win)) preview_close(win);
    win->current = tab;
    gtk_stack_set_visible_child(GTK_STACK(win->pages), tab->page);
    g_signal_handlers_block_matched(win->search_entry, G_SIGNAL_MATCH_DATA, 0, 0, NULL, NULL, win);
    gtk_entry_set_text(GTK_ENTRY(win->search_entry), tab->query ? tab->query : "");
    g_signal_handlers_unblock_matched(win->search_entry, G_SIGNAL_MATCH_DATA, 0, 0, NULL, NULL, win);
    g_signal_handlers_block_by_func(win->search_button, search_toggled, win);
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(win->search_button), tab->query != NULL);
    gtk_revealer_set_reveal_child(GTK_REVEALER(win->search_revealer), tab->query != NULL);
    g_signal_handlers_unblock_by_func(win->search_button, search_toggled, win);
    update_tab_strip(win);
    update_header(win);
    update_free_space(win);
    tab_update_status(tab);
    sidebar_select(win->sidebar, tab->location, tab->virtual_kind);
    view_focus(tab);
}

static void banner_clicked(GtkButton *b, gpointer data) {
    (void)b;
    Tab *tab = data;
    if (in_trash(tab)) ops_empty_trash(GTK_WINDOW(tab->win->window));
}

static Tab *tab_new(FilesWindow *win, GFile *location, const char *virtual_kind) {
    Tab *tab = g_new0(Tab, 1);
    tab->win = win;
    g_autoptr(GSettings) s = NULL;
    g_autofree char *mode = g_settings_get_string(files_settings(), "default-view");
    tab->mode = g_str_equal(mode, "list") ? VIEW_LIST : g_str_equal(mode, "columns") ? VIEW_COLUMNS : VIEW_GRID;
    view_build(tab);

    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    tab->banner = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_style_context_add_class(gtk_widget_get_style_context(tab->banner), "banner");
    tab->banner_label = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(tab->banner_label), 0);
    gtk_box_pack_start(GTK_BOX(tab->banner), tab->banner_label, TRUE, TRUE, 0);
    tab->banner_button = gtk_button_new_with_label("");
    g_signal_connect(tab->banner_button, "clicked", G_CALLBACK(banner_clicked), tab);
    gtk_box_pack_end(GTK_BOX(tab->banner), tab->banner_button, FALSE, FALSE, 0);
    gtk_widget_show_all(tab->banner);
    gtk_widget_set_no_show_all(tab->banner, TRUE);
    gtk_widget_hide(tab->banner);
    gtk_box_pack_start(GTK_BOX(box), tab->banner, FALSE, FALSE, 0);

    GtkWidget *overlay = gtk_overlay_new();
    gtk_container_add(GTK_CONTAINER(overlay), tab->stack);
    tab->empty = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_style_context_add_class(gtk_widget_get_style_context(tab->empty), "empty-state");
    gtk_widget_set_halign(tab->empty, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(tab->empty, GTK_ALIGN_CENTER);
    GtkWidget *img = gtk_image_new_from_icon_name("folder-symbolic", GTK_ICON_SIZE_DIALOG);
    gtk_image_set_pixel_size(GTK_IMAGE(img), 64);
    gtk_widget_set_opacity(img, 0.35);
    g_object_set_data(G_OBJECT(tab->empty), "icon", img);
    tab->empty_title = gtk_label_new("");
    gtk_style_context_add_class(gtk_widget_get_style_context(tab->empty_title), "title");
    tab->empty_detail = gtk_label_new("");
    gtk_label_set_line_wrap(GTK_LABEL(tab->empty_detail), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(tab->empty_detail), 48);
    gtk_label_set_justify(GTK_LABEL(tab->empty_detail), GTK_JUSTIFY_CENTER);
    gtk_box_pack_start(GTK_BOX(tab->empty), img, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(tab->empty), tab->empty_title, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(tab->empty), tab->empty_detail, FALSE, FALSE, 0);
    gtk_widget_show_all(tab->empty);
    gtk_widget_set_no_show_all(tab->empty, TRUE);
    gtk_widget_hide(tab->empty);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), tab->empty);
    gtk_overlay_set_overlay_pass_through(GTK_OVERLAY(overlay), tab->empty, TRUE);
    gtk_box_pack_start(GTK_BOX(box), overlay, TRUE, TRUE, 0);
    tab->page = box;
    gtk_widget_show_all(box);
    gtk_stack_add_named(GTK_STACK(tab->stack), gtk_label_new(""), "none");

    /* its button in the tab strip */
    GtkWidget *ev = gtk_event_box_new();
    GtkWidget *tb = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_style_context_add_class(gtk_widget_get_style_context(ev), "files-tab");
    tab->tab_label = gtk_label_new("");
    gtk_label_set_ellipsize(GTK_LABEL(tab->tab_label), PANGO_ELLIPSIZE_END);
    gtk_label_set_width_chars(GTK_LABEL(tab->tab_label), 8);
    gtk_label_set_max_width_chars(GTK_LABEL(tab->tab_label), 22);
    gtk_widget_set_hexpand(tab->tab_label, TRUE);
    GtkWidget *close = gtk_button_new_from_icon_name("window-close-symbolic", GTK_ICON_SIZE_MENU);
    gtk_widget_set_tooltip_text(close, "Close Tab");
    g_signal_connect(close, "clicked", G_CALLBACK(tab_close_clicked), tab);
    gtk_box_pack_start(GTK_BOX(tb), tab->tab_label, TRUE, TRUE, 0);
    gtk_box_pack_end(GTK_BOX(tb), close, FALSE, FALSE, 0);
    gtk_container_add(GTK_CONTAINER(ev), tb);
    gtk_widget_set_hexpand(ev, TRUE);
    g_signal_connect(ev, "button-press-event", G_CALLBACK(tab_button_clicked), tab);
    tab->tab_button = ev;
    gtk_box_pack_start(GTK_BOX(win->tab_box), ev, TRUE, TRUE, 0);
    gtk_widget_show_all(ev);

    gtk_stack_add_named(GTK_STACK(win->pages), tab->page, NULL);
    g_ptr_array_add(win->tabs, tab);
    tab_navigate(tab, location, virtual_kind, FALSE);
    return tab;
}

void window_switch_to(FilesWindow *win, Tab *tab) { switch_tab(win, tab); }

void window_new_tab(FilesWindow *win, GFile *location, const char *virtual_kind) {
    Tab *t = tab_new(win, location, virtual_kind);
    switch_tab(win, t);
}

static void tab_free(Tab *tab) {
    if (tab->search) search_cancel(tab->search);
    if (tab->search_timeout) g_source_remove(tab->search_timeout);
    if (tab->typeahead_timeout) g_source_remove(tab->typeahead_timeout);
    if (tab->spring_timeout) g_source_remove(tab->spring_timeout);
    if (tab->dir) {
        g_signal_handlers_disconnect_by_data(dir_store(tab->dir), tab);
        dir_free(tab->dir);
    }
    if (tab->search_dir) {
        g_signal_handlers_disconnect_by_data(dir_store(tab->search_dir), tab);
        dir_free(tab->search_dir);
    }
    g_ptr_array_unref(tab->cols);
    g_list_free_full(tab->back, (GDestroyNotify)loc_free);
    g_list_free_full(tab->forward, (GDestroyNotify)loc_free);
    g_list_free_full(tab->pending_select, g_object_unref);
    g_clear_pointer(&tab->press_path, gtk_tree_path_free);
    g_clear_pointer(&tab->click_path, gtk_tree_path_free);
    g_clear_pointer(&tab->spring_path, gtk_tree_path_free);
    g_clear_error(&tab->error);
    g_clear_object(&tab->location);
    g_free(tab->virtual_kind);
    g_free(tab->query);
    g_free(tab->typeahead);
    g_free(tab);
}

static void tab_close(Tab *tab) {
    FilesWindow *win = tab->win;
    if (win->tabs->len == 1) {
        gtk_window_close(GTK_WINDOW(win->window));
        return;
    }
    guint i;
    g_ptr_array_find(win->tabs, tab, &i);
    g_ptr_array_remove_index(win->tabs, i);
    if (win->current == tab) {
        Tab *next = win->tabs->pdata[MIN(i, win->tabs->len - 1)];
        switch_tab(win, next);
    }
    gtk_widget_destroy(tab->tab_button);
    gtk_widget_destroy(tab->page);
    tab_free(tab);
    update_tab_strip(win);
}

/* ---- selection ---- */
void tab_selection_changed(Tab *tab) {
    if (tab->win->current != tab) return;
    tab_update_status(tab);
    update_actions(tab->win);
    if (preview_is_open(tab->win)) preview_follow(tab->win);
}

/* New files show up through the folder monitor, which can lag the end of the operation by a moment: keep trying
 * for two seconds until all of them are listed. */
typedef struct {
    FilesWindow *win;
    Tab *tab;
    GList *files;
    int tries;
} SelectLater;

static gboolean all_listed(Tab *tab, GList *files) {
    Dir *dir = tab_shown(tab);
    GtkTreeIter iter;
    for (GList *l = files; l; l = l->next)
        if (!dir || !dir_find(dir, l->data, &iter)) return FALSE;
    return TRUE;
}

static gboolean select_later(gpointer data) {
    SelectLater *s = data;
    gboolean alive = g_list_find(windows, s->win) && s->win->current == s->tab;
    if (alive && (all_listed(s->tab, s->files) || ++s->tries >= 14)) {
        view_select_files(s->tab, s->files);
        alive = FALSE;
    }
    if (alive) return G_SOURCE_CONTINUE;
    g_list_free_full(s->files, g_object_unref);
    g_free(s);
    return G_SOURCE_REMOVE;
}

void files_window_select(FilesWindow *win, GList *files) {
    Tab *tab = win->current;
    if (!tab || !files) return;
    if (all_listed(tab, files)) {
        view_select_files(tab, files);
        return;
    }
    SelectLater *s = g_new0(SelectLater, 1);
    s->win = win;
    s->tab = tab;
    s->files = g_list_copy_deep(files, ref_copy, NULL);
    g_timeout_add(150, select_later, s);
}

/* ---- opening ---- */
static GFile *target_of(GFile *file, GFileInfo *info) {
    const char *target = info ? g_file_info_get_attribute_string(info, G_FILE_ATTRIBUTE_STANDARD_TARGET_URI) : NULL;
    if (target) return g_file_new_for_uri(target);
    return g_object_ref(file);
}

static gboolean opens_as_folder(GFileInfo *info) {
    if (!info) return FALSE;
    GFileType t = g_file_info_get_file_type(info);
    return t == G_FILE_TYPE_DIRECTORY || t == G_FILE_TYPE_MOUNTABLE ||
           (t == G_FILE_TYPE_SHORTCUT && g_file_info_get_attribute_string(info, G_FILE_ATTRIBUTE_STANDARD_TARGET_URI));
}

void tab_activate(Tab *tab, GList *files, GList *infos, int how) {
    FilesWindow *win = tab->win;
    GList *docs = NULL;
    gboolean navigated = FALSE;
    for (GList *f = files, *i = infos; f; f = f->next, i = i ? i->next : NULL) {
        GFileInfo *info = i ? i->data : NULL;
        if (opens_as_folder(info)) {
            g_autoptr(GFile) target = target_of(f->data, info);
            if (how == 2) {
                FilesWindow *w = files_window_new(gtk_window_get_application(GTK_WINDOW(win->window)), target);
                files_window_present(w, NULL);
            } else if (how == 1 || navigated) {
                Tab *t = tab_new(win, target, NULL);
                update_tab_strip(win);
                (void)t;
            } else {
                tab_navigate(tab, target, NULL, TRUE);
                navigated = TRUE;
            }
        } else {
            docs = g_list_append(docs, f->data);
        }
    }
    if (docs) open_files(GTK_WINDOW(win->window), docs);
    g_list_free(docs);
}

/* ---- dropping ---- */
static gboolean same_filesystem(GFile *a, GFile *b) {
    g_autoptr(GFileInfo) ia = g_file_query_info(a, G_FILE_ATTRIBUTE_ID_FILESYSTEM, 0, NULL, NULL);
    g_autoptr(GFileInfo) ib = g_file_query_info(b, G_FILE_ATTRIBUTE_ID_FILESYSTEM, 0, NULL, NULL);
    const char *fa = ia ? g_file_info_get_attribute_string(ia, G_FILE_ATTRIBUTE_ID_FILESYSTEM) : NULL;
    const char *fb = ib ? g_file_info_get_attribute_string(ib, G_FILE_ATTRIBUTE_ID_FILESYSTEM) : NULL;
    return fa && fb && g_str_equal(fa, fb);
}

GdkDragAction tab_drop_action(GFile *target_dir, GList *files, GdkDragContext *ctx) {
    if (!target_dir) return 0;
    GdkDragAction offered = gdk_drag_context_get_actions(ctx);
    GdkDragAction suggested = gdk_drag_context_get_suggested_action(ctx);
    GdkModifierType mods = 0;
    GdkDevice *dev = gdk_drag_context_get_device(ctx);
    if (dev) {
        GdkWindow *root = gdk_screen_get_root_window(gdk_screen_get_default());
        gdk_window_get_device_position(root, dev, NULL, NULL, &mods);
    }
    if ((mods & GDK_CONTROL_MASK) && (mods & GDK_SHIFT_MASK) && (offered & GDK_ACTION_LINK)) return GDK_ACTION_LINK;
    if ((mods & GDK_CONTROL_MASK) && (offered & GDK_ACTION_COPY)) return GDK_ACTION_COPY;
    if ((mods & GDK_SHIFT_MASK) && (offered & GDK_ACTION_MOVE)) return GDK_ACTION_MOVE;
    if (suggested == GDK_ACTION_ASK) return GDK_ACTION_ASK;
    if (!files) return suggested ? suggested : GDK_ACTION_COPY;
    for (GList *l = files; l; l = l->next) {
        if (g_file_equal(l->data, target_dir)) return 0; /* onto itself */
        g_autoptr(GFile) parent = g_file_get_parent(l->data);
        if (parent && g_file_equal(parent, target_dir) && files->next == NULL) return 0;
    }
    /* Finder's rule: move within a disk, copy to another one. */
    if ((offered & GDK_ACTION_MOVE) && g_file_has_uri_scheme(target_dir, "file") &&
        g_file_has_uri_scheme(files->data, "file") && same_filesystem(files->data, target_dir))
        return GDK_ACTION_MOVE;
    if (g_file_has_uri_scheme(files->data, "trash") && (offered & GDK_ACTION_MOVE)) return GDK_ACTION_MOVE;
    return (offered & GDK_ACTION_COPY) ? GDK_ACTION_COPY : suggested;
}

typedef struct {
    Tab *tab;
    GList *files;
    GFile *target;
} DropAsk;

static void drop_ask_action(GtkWidget *item, gpointer data) {
    DropAsk *d = data;
    OpKind kind = (OpKind)GPOINTER_TO_INT(g_object_get_data(G_OBJECT(item), "kind"));
    ops_copy(GTK_WINDOW(d->tab->win->window), d->files, d->target, kind, NULL, NULL);
}

static void drop_ask_free(gpointer data) {
    DropAsk *d = data;
    g_list_free_full(d->files, g_object_unref);
    g_object_unref(d->target);
    g_free(d);
}

void tab_drop(Tab *tab, GFile *target_dir, GList *files, GdkDragAction action) {
    if (!target_dir || !files) return;
    GtkWindow *w = GTK_WINDOW(tab->win->window);
    if (g_file_has_uri_scheme(target_dir, "trash")) {
        ops_trash(w, files);
        return;
    }
    if (action == GDK_ACTION_ASK) {
        GtkWidget *menu = gtk_menu_new();
        DropAsk *d = g_new0(DropAsk, 1);
        d->tab = tab;
        d->files = g_list_copy_deep(files, ref_copy, NULL);
        d->target = g_object_ref(target_dir);
        g_object_set_data_full(G_OBJECT(menu), "drop", d, drop_ask_free);
        static const struct { const char *label; OpKind kind; } items[] = {
            {"Move Here", OP_MOVE}, {"Copy Here", OP_COPY}, {"Link Here", OP_LINK}};
        for (guint i = 0; i < G_N_ELEMENTS(items); i++) {
            GtkWidget *it = gtk_menu_item_new_with_label(items[i].label);
            g_object_set_data(G_OBJECT(it), "kind", GINT_TO_POINTER(items[i].kind));
            g_signal_connect(it, "activate", G_CALLBACK(drop_ask_action), d);
            gtk_menu_shell_append(GTK_MENU_SHELL(menu), it);
        }
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new());
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_menu_item_new_with_label("Cancel"));
        gtk_widget_show_all(menu);
        gtk_menu_attach_to_widget(GTK_MENU(menu), tab->win->window, NULL);
        gtk_menu_popup_at_pointer(GTK_MENU(menu), NULL);
        return;
    }
    OpKind kind = action == GDK_ACTION_MOVE ? OP_MOVE : action == GDK_ACTION_LINK ? OP_LINK : OP_COPY;
    ops_copy(w, files, target_dir, kind, NULL, NULL);
}

/* ---- clipboard ---- */
static void clipboard_get(GtkClipboard *cb, GtkSelectionData *sel, guint info, gpointer data) {
    (void)cb;
    char *text = data; /* "copy\nuri\nuri" */
    if (info == 0) {
        gtk_selection_data_set(sel, gtk_selection_data_get_target(sel), 8, (const guchar *)text, (int)strlen(text));
        return;
    }
    g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
    if (info == 1) {
        gtk_selection_data_set_uris(sel, lines + 1);
        return;
    }
    GString *paths = g_string_new(NULL);
    for (char **l = lines + 1; *l; l++) {
        g_autoptr(GFile) f = g_file_new_for_uri(*l);
        g_autofree char *p = g_file_get_parse_name(f);
        g_string_append_printf(paths, "%s%s", paths->len ? "\n" : "", p);
    }
    gtk_selection_data_set_text(sel, paths->str, -1);
    g_string_free(paths, TRUE);
}

static void clear_cut(void) {
    for (GList *w = windows; w; w = w->next) {
        FilesWindow *win = w->data;
        g_list_free_full(win->cut_files, g_object_unref);
        win->cut_files = NULL;
        for (guint i = 0; i < win->tabs->len; i++) {
            Tab *t = win->tabs->pdata[i];
            if (t->dir) dir_set_cut(t->dir, NULL);
        }
    }
}

static void clipboard_clear(GtkClipboard *cb, gpointer data) {
    (void)cb;
    g_free(data);
    clear_cut();
}

void clipboard_put(GtkWidget *widget, GList *files, gboolean cut) {
    if (!files) return;
    GtkClipboard *cb = gtk_widget_get_clipboard(widget, GDK_SELECTION_CLIPBOARD);
    GString *s = g_string_new(cut ? "cut" : "copy");
    for (GList *l = files; l; l = l->next) {
        g_autofree char *uri = g_file_get_uri(l->data);
        g_string_append_printf(s, "\n%s", uri);
    }
    GtkTargetList *list = gtk_target_list_new(NULL, 0);
    gtk_target_list_add(list, gdk_atom_intern_static_string("x-special/gnome-copied-files"), 0, 0);
    gtk_target_list_add_uri_targets(list, 1);
    gtk_target_list_add_text_targets(list, 2);
    int n;
    GtkTargetEntry *entries = gtk_target_table_new_from_list(list, &n);
    char *text = g_string_free(s, FALSE);
    gtk_clipboard_set_with_data(cb, entries, (guint)n, clipboard_get, clipboard_clear, text);
    gtk_clipboard_set_can_store(cb, NULL, 0);
    gtk_target_table_free(entries, n);
    gtk_target_list_unref(list);
    if (cut) {
        for (GList *w = windows; w; w = w->next) {
            FilesWindow *win = w->data;
            win->cut_files = g_list_copy_deep(files, ref_copy, NULL);
            for (guint i = 0; i < win->tabs->len; i++) {
                Tab *t = win->tabs->pdata[i];
                if (t->dir) dir_set_cut(t->dir, files);
            }
        }
    }
}

static void extracted(GList *created, gpointer data);

typedef struct {
    FilesWindow *win;
    GFile *target;
} Paste;

static void paste_received(GtkClipboard *cb, GtkSelectionData *sel, gpointer data) {
    (void)cb;
    Paste *p = data;
    const guchar *raw = gtk_selection_data_get_data(sel);
    int len = gtk_selection_data_get_length(sel);
    GList *files = NULL;
    gboolean cut = FALSE;
    if (raw && len > 0) {
        g_autofree char *text = g_strndup((const char *)raw, (gsize)len);
        g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
        if (lines[0]) {
            cut = g_str_equal(g_strstrip(lines[0]), "cut");
            for (char **l = lines + 1; *l; l++)
                if (**l) files = g_list_append(files, g_file_new_for_uri(g_strstrip(*l)));
        }
    }
    if (!files) {
        g_auto(GStrv) uris = gtk_selection_data_get_uris(sel);
        files = uris_to_files(uris);
    }
    if (files && g_list_find(windows, p->win)) {
        /* like Finder, the pasted items end up selected */
        ops_copy(GTK_WINDOW(p->win->window), files, p->target, cut ? OP_MOVE : OP_COPY, extracted, p->win);
        if (cut) gtk_clipboard_clear(gtk_widget_get_clipboard(p->win->window, GDK_SELECTION_CLIPBOARD));
    }
    g_list_free_full(files, g_object_unref);
    g_object_unref(p->target);
    g_free(p);
}

static void paste_into(FilesWindow *win, GFile *target) {
    if (!target) return;
    Paste *p = g_new0(Paste, 1);
    p->win = win;
    p->target = g_object_ref(target);
    GtkClipboard *cb = gtk_widget_get_clipboard(win->window, GDK_SELECTION_CLIPBOARD);
    GdkAtom special = gdk_atom_intern_static_string("x-special/gnome-copied-files");
    if (gtk_clipboard_wait_is_target_available(cb, special))
        gtk_clipboard_request_contents(cb, special, paste_received, p);
    else
        gtk_clipboard_request_contents(cb, gdk_atom_intern_static_string("text/uri-list"), paste_received, p);
}

/* ---- rename ---- */
typedef struct {
    Tab *tab;
    GFile *file;
    GtkWidget *popover, *entry, *error;
    gboolean is_dir;
} Rename;

static void rename_free(gpointer data) {
    Rename *r = data;
    g_clear_object(&r->file);
    g_free(r);
}

static void rename_commit(GtkWidget *w, gpointer data) {
    (void)w;
    Rename *r = data;
    const char *name = gtk_entry_get_text(GTK_ENTRY(r->entry));
    g_autofree char *old = g_file_get_basename(r->file);
    if (!*name || g_strcmp0(name, old) == 0) {
        gtk_popover_popdown(GTK_POPOVER(r->popover));
        return;
    }
    if (strchr(name, '/')) {
        gtk_label_set_text(GTK_LABEL(r->error), "Names cannot contain “/”.");
        gtk_widget_show(r->error);
        return;
    }
    g_autoptr(GFile) parent = g_file_get_parent(r->file);
    g_autoptr(GFile) dest = parent ? g_file_get_child_for_display_name(parent, name, NULL) : NULL;
    if (dest && g_file_query_exists(dest, NULL)) {
        gtk_label_set_text(GTK_LABEL(r->error), r->is_dir ? "A folder with that name already exists."
                                                         : "A file with that name already exists.");
        gtk_widget_show(r->error);
        return;
    }
    GFile *renamed = NULL;
    Tab *tab = r->tab;
    if (ops_rename(GTK_WINDOW(tab->win->window), r->file, name, &renamed)) {
        g_list_free_full(tab->pending_select, g_object_unref);
        tab->pending_select = g_list_append(NULL, renamed);
    }
    gtk_popover_popdown(GTK_POPOVER(r->popover));
}

static void rename_changed(GtkEditable *e, gpointer data) {
    (void)e;
    gtk_widget_hide(((Rename *)data)->error);
}

static gboolean destroy_later(gpointer data) {
    gtk_widget_destroy(data);
    return G_SOURCE_REMOVE;
}

static void rename_closed(GtkPopover *p, gpointer data) {
    Rename *r = data;
    view_focus(r->tab);
    g_idle_add(destroy_later, p);
}

static void start_rename_of(Tab *tab, GFile *file) {
    GtkWidget *view = tab->active;
    Dir *dir = tab_shown(tab);
    GtkTreeIter iter;
    if (!view || !dir || !dir_find(dir, file, &iter)) return;
    GtkTreePath *path = gtk_tree_model_get_path(view_model(view), &iter);
    GdkRectangle rect;
    if (GTK_IS_TREE_VIEW(view)) gtk_tree_view_scroll_to_cell(GTK_TREE_VIEW(view), path, NULL, FALSE, 0, 0);
    else gtk_icon_view_scroll_to_path(GTK_ICON_VIEW(view), path, FALSE, 0, 0);
    gboolean have = view_cell_rect(view, path, &rect);
    GFileInfo *info = NULL;
    gtk_tree_model_get(view_model(view), &iter, COL_INFO, &info, -1);
    gtk_tree_path_free(path);
    Rename *r = g_new0(Rename, 1);
    r->tab = tab;
    r->file = g_object_ref(file);
    r->is_dir = info && g_file_info_get_file_type(info) == G_FILE_TYPE_DIRECTORY;
    const char *name = info ? g_file_info_get_edit_name(info) : NULL;
    g_autofree char *base = name ? g_strdup(name) : g_file_get_basename(file);
    g_clear_object(&info);
    r->popover = gtk_popover_new(view);
    gtk_style_context_add_class(gtk_widget_get_style_context(r->popover), "files-popover");
    if (have) gtk_popover_set_pointing_to(GTK_POPOVER(r->popover), &rect);
    gtk_popover_set_position(GTK_POPOVER(r->popover), GTK_POS_BOTTOM);
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    GtkWidget *title = gtk_label_new(r->is_dir ? "Folder Name" : "File Name");
    gtk_label_set_xalign(GTK_LABEL(title), 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(title), "op-title");
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    r->entry = gtk_entry_new();
    gtk_entry_set_width_chars(GTK_ENTRY(r->entry), 30);
    gtk_entry_set_text(GTK_ENTRY(r->entry), base);
    GtkWidget *ok = gtk_button_new_with_mnemonic("_Rename");
    gtk_style_context_add_class(gtk_widget_get_style_context(ok), "suggested-action");
    gtk_box_pack_start(GTK_BOX(row), r->entry, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(row), ok, FALSE, FALSE, 0);
    r->error = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(r->error), 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(r->error), "dim-label");
    gtk_box_pack_start(GTK_BOX(box), title, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), row, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), r->error, FALSE, FALSE, 0);
    gtk_container_add(GTK_CONTAINER(r->popover), box);
    gtk_widget_show_all(box);
    gtk_widget_hide(r->error);
    g_object_set_data_full(G_OBJECT(r->popover), "rename", r, rename_free);
    g_signal_connect(r->entry, "activate", G_CALLBACK(rename_commit), r);
    g_signal_connect(ok, "clicked", G_CALLBACK(rename_commit), r);
    g_signal_connect(r->entry, "changed", G_CALLBACK(rename_changed), r);
    g_signal_connect(r->popover, "closed", G_CALLBACK(rename_closed), r);
    gtk_popover_popup(GTK_POPOVER(r->popover));
    gtk_widget_grab_focus(r->entry);
    /* Select the name without its extension, as Finder does. */
    const char *dot = r->is_dir ? NULL : strrchr(base, '.');
    int end = dot && dot != base ? (int)g_utf8_pointer_to_offset(base, dot) : -1;
    gtk_editable_select_region(GTK_EDITABLE(r->entry), 0, end);
}

void tab_start_rename(Tab *tab) {
    GList *files = tab_selection(tab, NULL);
    if (g_list_length(files) == 1) start_rename_of(tab, files->data);
    else if (files) rename_batch_show(GTK_WINDOW(tab->win->window), files);
    g_list_free_full(files, g_object_unref);
}

static gboolean rename_new(gpointer data) {
    Tab *tab = data;
    if (tab->pending_select) {
        GtkTreeIter iter;
        Dir *dir = tab_shown(tab);
        GFile *f = tab->pending_select->data;
        if (dir && dir_find(dir, f, &iter)) {
            g_autoptr(GFile) file = g_object_ref(f);
            view_select_files(tab, tab->pending_select);
            start_rename_of(tab, file);
            return G_SOURCE_REMOVE;
        }
        return G_SOURCE_CONTINUE; /* not listed yet */
    }
    return G_SOURCE_REMOVE;
}

/* ---- actions ---- */
#define ACTION(name) static void act_##name(GSimpleAction *a, GVariant *p, gpointer data)
#define UNUSED (void)a; (void)p
#define WIN FilesWindow *win = data; Tab *tab = win->current; if (!tab) return

static GList *selection(FilesWindow *win, GList **infos) { return tab_selection(win->current, infos); }

ACTION(new_window) {
    UNUSED;
    WIN;
    GFile *loc = tab->location ? tab->location : NULL;
    g_autoptr(GFile) home = g_file_new_for_path(g_get_home_dir());
    FilesWindow *w = files_window_new(gtk_window_get_application(GTK_WINDOW(win->window)), loc ? loc : home);
    files_window_present(w, NULL);
}
ACTION(new_tab) { UNUSED; WIN; window_new_tab(win, tab->location, tab->virtual_kind); }
ACTION(close_tab) { UNUSED; WIN; tab_close(tab); }
ACTION(next_tab) {
    UNUSED;
    WIN;
    guint i;
    g_ptr_array_find(win->tabs, tab, &i);
    switch_tab(win, win->tabs->pdata[(i + 1) % win->tabs->len]);
}
ACTION(prev_tab) {
    UNUSED;
    WIN;
    guint i;
    g_ptr_array_find(win->tabs, tab, &i);
    switch_tab(win, win->tabs->pdata[(i + win->tabs->len - 1) % win->tabs->len]);
}
ACTION(back) { UNUSED; WIN; go_history(tab, TRUE); }
ACTION(forward) { UNUSED; WIN; go_history(tab, FALSE); }
ACTION(up) {
    UNUSED;
    WIN;
    if (!tab->location || tab->virtual_kind) return;
    g_autoptr(GFile) parent = g_file_get_parent(tab->location);
    if (parent) tab_navigate(tab, parent, NULL, TRUE);
}
ACTION(home) {
    UNUSED;
    WIN;
    g_autoptr(GFile) home = g_file_new_for_path(g_get_home_dir());
    tab_navigate(tab, home, NULL, TRUE);
}
ACTION(reload) { UNUSED; WIN; tab_load(tab); }
ACTION(location) { UNUSED; WIN; show_location_entry(win, TRUE); }
ACTION(search) {
    UNUSED;
    WIN;
    if (gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(win->search_button))) gtk_widget_grab_focus(win->search_entry);
    else gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(win->search_button), TRUE);
}

static void set_view(FilesWindow *win, const char *name) {
    Tab *tab = win->current;
    ViewMode m = g_str_equal(name, "list") ? VIEW_LIST : g_str_equal(name, "columns") ? VIEW_COLUMNS : VIEW_GRID;
    if (!tab) return;
    GList *sel = tab_selection(tab, NULL);
    view_set_mode(tab, m);
    if (sel) view_select_files(tab, sel);
    g_list_free_full(sel, g_object_unref);
    g_settings_set_string(files_settings(), "default-view", name);
    update_header(win);
    tab_update_status(tab);
    update_empty(tab);
    view_focus(tab);
}

static void act_view(GSimpleAction *a, GVariant *value, gpointer data) {
    g_simple_action_set_state(a, value);
    set_view(data, g_variant_get_string(value, NULL));
}

static void act_sort(GSimpleAction *a, GVariant *value, gpointer data) {
    FilesWindow *win = data;
    g_simple_action_set_state(a, value);
    const char *s = g_variant_get_string(value, NULL);
    SortKey key = g_str_equal(s, "size") ? SORT_SIZE : g_str_equal(s, "modified") ? SORT_MTIME
                : g_str_equal(s, "kind") ? SORT_KIND : SORT_NAME;
    if (key != win->sort_key) {
        win->sort_key = key;
        win->sort_desc = key == SORT_MTIME || key == SORT_SIZE;
    }
    g_settings_set_string(files_settings(), "sort-key", s);
    g_settings_set_boolean(files_settings(), "sort-descending", win->sort_desc);
    for (guint i = 0; i < win->tabs->len; i++) {
        Tab *t = win->tabs->pdata[i];
        if (t->dir && !(t->virtual_kind && g_str_equal(t->virtual_kind, "recent")))
            dir_set_sort(t->dir, win->sort_key, win->sort_desc);
        for (guint c = 0; t->cols && c < t->cols->len; c++)
            dir_set_sort(((Column *)t->cols->pdata[c])->dir, win->sort_key, win->sort_desc);
        GtkTreeViewColumn *cols[] = {t->name_column, t->size_column, t->kind_column, t->date_column};
        SortKey keys[] = {SORT_NAME, SORT_SIZE, SORT_KIND, SORT_MTIME};
        for (int k = 0; k < 4; k++) {
            gtk_tree_view_column_set_sort_indicator(cols[k], keys[k] == win->sort_key);
            gtk_tree_view_column_set_sort_order(cols[k], win->sort_desc ? GTK_SORT_DESCENDING : GTK_SORT_ASCENDING);
        }
    }
}

static void act_reverse(GSimpleAction *a, GVariant *value, gpointer data) {
    FilesWindow *win = data;
    g_simple_action_set_state(a, value);
    win->sort_desc = g_variant_get_boolean(value);
    GAction *sort = g_action_map_lookup_action(G_ACTION_MAP(win->window), "sort");
    g_autoptr(GVariant) state = g_action_get_state(sort);
    SortKey keep = win->sort_key;
    gboolean desc = win->sort_desc;
    act_sort(G_SIMPLE_ACTION(sort), state, win);
    win->sort_key = keep;
    win->sort_desc = desc;
    act_sort(G_SIMPLE_ACTION(sort), state, win);
}

static void act_hidden(GSimpleAction *a, GVariant *value, gpointer data) {
    FilesWindow *win = data;
    g_simple_action_set_state(a, value);
    win->show_hidden = g_variant_get_boolean(value);
    g_settings_set_boolean(files_settings(), "show-hidden", win->show_hidden);
    for (guint i = 0; i < win->tabs->len; i++) {
        Tab *t = win->tabs->pdata[i];
        if (!t->virtual_kind) tab_load(t);
    }
}

static void zoom(FilesWindow *win, int dir) {
    static const int sizes[] = {32, 48, 64, 80, 96, 128, 160};
    int n = G_N_ELEMENTS(sizes), i = 0;
    while (i < n - 1 && sizes[i] < win->grid_size) i++;
    i = CLAMP(i + dir, 0, n - 1);
    gtk_range_set_value(GTK_RANGE(win->zoom), sizes[i]);
}
ACTION(zoom_in) { UNUSED; WIN; (void)tab; zoom(win, 1); }
ACTION(zoom_out) { UNUSED; WIN; (void)tab; zoom(win, -1); }
ACTION(zoom_reset) { UNUSED; WIN; (void)tab; gtk_range_set_value(GTK_RANGE(win->zoom), 64); }

ACTION(open) {
    UNUSED;
    WIN;
    GList *infos = NULL;
    GList *files = selection(win, &infos);
    tab_activate(tab, files, infos, 0);
    g_list_free_full(files, g_object_unref);
    g_list_free_full(infos, g_object_unref);
}
ACTION(open_tab) {
    UNUSED;
    WIN;
    GList *infos = NULL;
    GList *files = selection(win, &infos);
    tab_activate(tab, files, infos, 1);
    g_list_free_full(files, g_object_unref);
    g_list_free_full(infos, g_object_unref);
}
ACTION(open_window) {
    UNUSED;
    WIN;
    GList *infos = NULL;
    GList *files = selection(win, &infos);
    tab_activate(tab, files, infos, 2);
    g_list_free_full(files, g_object_unref);
    g_list_free_full(infos, g_object_unref);
}
ACTION(open_with) {
    (void)a;
    WIN;
    (void)tab;
    g_autoptr(GDesktopAppInfo) app = g_desktop_app_info_new(g_variant_get_string(p, NULL));
    GList *files = selection(win, NULL);
    if (app) openwith_launch(GTK_WINDOW(win->window), files, G_APP_INFO(app));
    g_list_free_full(files, g_object_unref);
}
ACTION(open_with_other) {
    UNUSED;
    WIN;
    (void)tab;
    GList *files = selection(win, NULL);
    openwith_choose(GTK_WINDOW(win->window), files);
    g_list_free_full(files, g_object_unref);
}
ACTION(open_location) {
    UNUSED;
    WIN;
    GList *files = selection(win, NULL);
    if (files) {
        g_autoptr(GFile) parent = g_file_get_parent(files->data);
        if (parent) {
            GList *sel = g_list_append(NULL, g_object_ref(files->data));
            tab_navigate(tab, parent, NULL, TRUE);
            g_list_free_full(tab->pending_select, g_object_unref);
            tab->pending_select = sel;
        }
    }
    g_list_free_full(files, g_object_unref);
}
ACTION(terminal) {
    UNUSED;
    WIN;
    GList *infos = NULL;
    GList *files = selection(win, &infos);
    GFile *dir = files && !files->next && opens_as_folder(infos->data) ? files->data : tab_folder(tab);
    if (dir) open_in_terminal(GTK_WINDOW(win->window), dir);
    g_list_free_full(files, g_object_unref);
    g_list_free_full(infos, g_object_unref);
}
ACTION(cut) {
    UNUSED;
    WIN;
    (void)tab;
    GList *files = selection(win, NULL);
    clipboard_put(win->window, files, TRUE);
    g_list_free_full(files, g_object_unref);
}
ACTION(copy) {
    UNUSED;
    WIN;
    (void)tab;
    GList *files = selection(win, NULL);
    clipboard_put(win->window, files, FALSE);
    g_list_free_full(files, g_object_unref);
}
ACTION(paste) { UNUSED; WIN; paste_into(win, tab_folder(tab)); }
ACTION(paste_into) {
    UNUSED;
    WIN;
    (void)tab;
    GList *files = selection(win, NULL);
    if (files) paste_into(win, files->data);
    g_list_free_full(files, g_object_unref);
}
ACTION(duplicate) {
    UNUSED;
    WIN;
    GList *files = selection(win, NULL);
    GFile *folder = tab_folder(tab);
    if (files && folder) ops_copy(GTK_WINDOW(win->window), files, folder, OP_DUPLICATE, NULL, NULL);
    g_list_free_full(files, g_object_unref);
}
ACTION(make_link) {
    UNUSED;
    WIN;
    GList *files = selection(win, NULL);
    GFile *folder = tab_folder(tab);
    if (files && folder) ops_copy(GTK_WINDOW(win->window), files, folder, OP_LINK, NULL, NULL);
    g_list_free_full(files, g_object_unref);
}

static void extracted(GList *created, gpointer data) {
    FilesWindow *win = data;
    if (g_list_find(windows, win) && created) files_window_select(win, created);
}

typedef struct {
    FilesWindow *win;
    GList *files;
    OpKind kind;
} ToFolder;

static void to_folder_response(GtkNativeDialog *d, int response, gpointer data) {
    ToFolder *t = data;
    if (response == GTK_RESPONSE_ACCEPT) {
        g_autoptr(GFile) dest = gtk_file_chooser_get_file(GTK_FILE_CHOOSER(d));
        if (dest && g_list_find(windows, t->win)) {
            if (t->kind == OP_EXTRACT) ops_extract(GTK_WINDOW(t->win->window), t->files, dest, extracted, t->win);
            else ops_copy(GTK_WINDOW(t->win->window), t->files, dest, t->kind, NULL, NULL);
        }
    }
    g_list_free_full(t->files, g_object_unref);
    g_free(t);
    g_object_unref(d);
}

static void choose_folder_for(FilesWindow *win, OpKind kind) {
    GList *files = selection(win, NULL);
    if (!files) return;
    GtkFileChooserNative *d = gtk_file_chooser_native_new(kind == OP_MOVE ? "Move To" : kind == OP_EXTRACT ? "Extract To" : "Copy To",
                                                          GTK_WINDOW(win->window),
                                                          GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER,
                                                          kind == OP_MOVE ? "_Move" : kind == OP_EXTRACT ? "_Extract" : "_Copy", "_Cancel");
    if (tab_folder(win->current)) gtk_file_chooser_set_current_folder_file(GTK_FILE_CHOOSER(d), tab_folder(win->current), NULL);
    ToFolder *t = g_new0(ToFolder, 1);
    t->win = win;
    t->files = files;
    t->kind = kind;
    g_signal_connect(d, "response", G_CALLBACK(to_folder_response), t);
    gtk_native_dialog_show(GTK_NATIVE_DIALOG(d));
}
ACTION(move_to) { UNUSED; WIN; (void)tab; choose_folder_for(win, OP_MOVE); }
ACTION(copy_to) { UNUSED; WIN; (void)tab; choose_folder_for(win, OP_COPY); }
ACTION(rename) { UNUSED; WIN; tab_start_rename(tab); }
ACTION(trash) {
    UNUSED;
    WIN;
    GList *files = selection(win, NULL);
    if (in_trash(tab)) ops_delete(GTK_WINDOW(win->window), files);
    else ops_trash(GTK_WINDOW(win->window), files);
    g_list_free_full(files, g_object_unref);
}
ACTION(delete) {
    UNUSED;
    WIN;
    (void)tab;
    GList *files = selection(win, NULL);
    ops_delete(GTK_WINDOW(win->window), files);
    g_list_free_full(files, g_object_unref);
}
ACTION(restore) {
    UNUSED;
    WIN;
    (void)tab;
    GList *files = selection(win, NULL);
    ops_restore(GTK_WINDOW(win->window), files);
    g_list_free_full(files, g_object_unref);
}
ACTION(empty_trash) { UNUSED; WIN; (void)tab; ops_empty_trash(GTK_WINDOW(win->window)); }
ACTION(new_folder) {
    UNUSED;
    WIN;
    GFile *folder = tab_folder(tab);
    if (!folder) return;
    g_autoptr(GFile) target = ops_unique_name(folder, "New Folder", TRUE);
    g_autofree char *name = g_file_get_basename(target);
    GFile *made = ops_mkdir(GTK_WINDOW(win->window), folder, name);
    if (!made) return;
    g_list_free_full(tab->pending_select, g_object_unref);
    tab->pending_select = g_list_append(NULL, made);
    g_timeout_add(60, rename_new, tab);
}
static void act_new_document(GSimpleAction *a, GVariant *p, gpointer data) {
    (void)a;
    WIN;
    GFile *folder = tab_folder(tab);
    if (!folder) return;
    const char *tpl = g_variant_get_string(p, NULL);
    g_autoptr(GFile) template_file = *tpl ? g_file_new_for_path(tpl) : NULL;
    g_autofree char *base = template_file ? g_file_get_basename(template_file) : g_strdup("Untitled Document");
    g_autoptr(GFile) target = ops_unique_name(folder, base, FALSE);
    g_autofree char *name = g_file_get_basename(target);
    GFile *made = ops_mkfile(GTK_WINDOW(win->window), folder, name, template_file);
    if (!made) return;
    g_list_free_full(tab->pending_select, g_object_unref);
    tab->pending_select = g_list_append(NULL, made);
    g_timeout_add(60, rename_new, tab);
}
ACTION(select_all) { UNUSED; WIN; view_select_all(tab, FALSE); }
ACTION(invert_selection) { UNUSED; WIN; view_select_all(tab, TRUE); }
ACTION(undo) { UNUSED; WIN; (void)tab; ops_undo(GTK_WINDOW(win->window)); }
ACTION(redo) { UNUSED; WIN; (void)tab; ops_redo(GTK_WINDOW(win->window)); }
ACTION(star) {
    UNUSED;
    WIN;
    GList *files = selection(win, NULL);
    gboolean all = TRUE;
    for (GList *l = files; l; l = l->next) all = all && starred_has(l->data);
    for (GList *l = files; l; l = l->next) starred_set(l->data, !all);
    g_list_free_full(files, g_object_unref);
    if (tab->virtual_kind && g_str_equal(tab->virtual_kind, "starred")) tab_load(tab);
    files_window_reload_all();
}
ACTION(bookmark) {
    UNUSED;
    WIN;
    GList *infos = NULL;
    GList *files = selection(win, &infos);
    if (files) {
        for (GList *f = files, *i = infos; f; f = f->next, i = i->next)
            if (opens_as_folder(i->data)) bookmarks_add(f->data);
    } else if (tab->location && !tab->virtual_kind) {
        bookmarks_add(tab->location);
    }
    g_list_free_full(files, g_object_unref);
    g_list_free_full(infos, g_object_unref);
}
ACTION(properties) {
    UNUSED;
    WIN;
    GList *files = selection(win, NULL);
    if (!files && tab->location && !tab->virtual_kind) files = g_list_append(NULL, g_object_ref(tab->location));
    if (files) props_show(GTK_WINDOW(win->window), files);
    g_list_free_full(files, g_object_unref);
}
ACTION(quick_look) { UNUSED; WIN; (void)tab; preview_toggle(win); }
ACTION(compress) {
    UNUSED;
    WIN;
    GList *files = selection(win, NULL);
    GFile *folder = tab_folder(tab);
    if (!files || !folder) {
        g_list_free_full(files, g_object_unref);
        return;
    }
    GtkWidget *d = gtk_dialog_new_with_buttons("Compress", GTK_WINDOW(win->window),
                                               GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT | GTK_DIALOG_USE_HEADER_BAR,
                                               "_Cancel", GTK_RESPONSE_CANCEL, "C_reate", GTK_RESPONSE_OK, NULL);
    gtk_dialog_set_default_response(GTK_DIALOG(d), GTK_RESPONSE_OK);
    GtkWidget *grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(grid), 10);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 10);
    gtk_container_set_border_width(GTK_CONTAINER(grid), 18);
    GtkWidget *entry = gtk_entry_new();
    gtk_entry_set_activates_default(GTK_ENTRY(entry), TRUE);
    gtk_entry_set_width_chars(GTK_ENTRY(entry), 28);
    g_autofree char *base = NULL;
    if (!files->next) {
        g_autofree char *b = g_file_get_basename(files->data);
        const char *dot = strrchr(b, '.');
        base = dot && dot != b ? g_strndup(b, (gsize)(dot - b)) : g_strdup(b);
    } else {
        base = g_strdup("Archive");
    }
    gtk_entry_set_text(GTK_ENTRY(entry), base);
    GtkWidget *format = gtk_combo_box_text_new();
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(format), "zip", ".zip — works everywhere");
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(format), "tar.xz", ".tar.xz — smaller, keeps permissions");
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(format), "tar.zst", ".tar.zst — fast, keeps permissions");
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(format), "7z", ".7z — smallest");
    gtk_combo_box_set_active_id(GTK_COMBO_BOX(format), "zip");
    GtkWidget *l1 = gtk_label_new("Name");
    GtkWidget *l2 = gtk_label_new("Format");
    gtk_label_set_xalign(GTK_LABEL(l1), 1);
    gtk_label_set_xalign(GTK_LABEL(l2), 1);
    gtk_grid_attach(GTK_GRID(grid), l1, 0, 0, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), entry, 1, 0, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), l2, 0, 1, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), format, 1, 1, 1, 1);
    gtk_container_add(GTK_CONTAINER(gtk_dialog_get_content_area(GTK_DIALOG(d))), grid);
    gtk_widget_show_all(grid);
    if (gtk_dialog_run(GTK_DIALOG(d)) == GTK_RESPONSE_OK && *gtk_entry_get_text(GTK_ENTRY(entry))) {
        const char *fmt = gtk_combo_box_get_active_id(GTK_COMBO_BOX(format));
        g_autofree char *name = g_strdup_printf("%s.%s", gtk_entry_get_text(GTK_ENTRY(entry)), fmt);
        g_autoptr(GFile) archive = ops_unique_name(folder, name, FALSE);
        ops_compress(GTK_WINDOW(win->window), files, archive, fmt, NULL, NULL);
        g_list_free_full(tab->pending_select, g_object_unref);
        tab->pending_select = g_list_append(NULL, g_object_ref(archive));
    }
    gtk_widget_destroy(d);
    g_list_free_full(files, g_object_unref);
}
ACTION(extract_here) {
    UNUSED;
    WIN;
    GList *files = selection(win, NULL);
    g_autoptr(GFile) parent = files ? g_file_get_parent(files->data) : NULL;
    GFile *dest = tab_folder(tab) ? tab_folder(tab) : parent;
    if (files && dest) ops_extract(GTK_WINDOW(win->window), files, dest, extracted, win);
    g_list_free_full(files, g_object_unref);
}
ACTION(extract_to) { UNUSED; WIN; (void)tab; choose_folder_for(win, OP_EXTRACT); }
static void connect_opened(GFile *location, gpointer data) {
    FilesWindow *win = data;
    if (g_list_find(windows, win) && win->current) tab_navigate(win->current, location, NULL, TRUE);
}
ACTION(connect) { UNUSED; WIN; (void)tab; connect_dialog_show(GTK_WINDOW(win->window), connect_opened, win); }
ACTION(close_window) { UNUSED; WIN; (void)tab; gtk_window_close(GTK_WINDOW(win->window)); }
ACTION(about) {
    UNUSED;
    WIN;
    (void)tab;
    gtk_show_about_dialog(GTK_WINDOW(win->window), "program-name", "Stillo Files", "logo-icon-name",
                          "org.stillo.Files", "comments", "Files and folders, here and on the network.",
                          "website", "https://stillo.org", "version", STILLO_FILES_VERSION, NULL);
}
ACTION(sidebar) {
    (void)a;
    WIN;
    (void)tab;
    g_autoptr(GVariant) s = g_action_get_state(G_ACTION(a));
    gboolean on = !g_variant_get_boolean(s);
    g_simple_action_set_state(a, g_variant_new_boolean(on));
    gtk_widget_set_visible(win->sidebar, on);
    (void)p;
}

static const GActionEntry entries[] = {
    {"new-window", act_new_window}, {"new-tab", act_new_tab}, {"close-tab", act_close_tab},
    {"next-tab", act_next_tab}, {"prev-tab", act_prev_tab}, {"back", act_back}, {"forward", act_forward},
    {"up", act_up}, {"home", act_home}, {"reload", act_reload}, {"location", act_location}, {"search", act_search},
    {"view", act_view, "s", "'grid'"}, {"sort", act_sort, "s", "'name'"},
    /* Boolean actions receive their new value on change-state. A key activation has no parameter. */
    {"reverse", NULL, NULL, "false", act_reverse}, {"show-hidden", NULL, NULL, "false", act_hidden},
    {"zoom-in", act_zoom_in}, {"zoom-out", act_zoom_out},
    {"zoom-reset", act_zoom_reset}, {"open", act_open}, {"open-tab", act_open_tab}, {"open-window", act_open_window},
    {"open-with", act_open_with, "s"}, {"open-with-other", act_open_with_other}, {"open-location", act_open_location},
    {"terminal", act_terminal}, {"cut", act_cut}, {"copy", act_copy}, {"paste", act_paste},
    {"paste-into", act_paste_into}, {"duplicate", act_duplicate}, {"make-link", act_make_link},
    {"move-to", act_move_to}, {"copy-to", act_copy_to}, {"rename", act_rename}, {"trash", act_trash},
    {"delete", act_delete}, {"restore", act_restore}, {"empty-trash", act_empty_trash},
    {"new-folder", act_new_folder}, {"new-document", act_new_document, "s"}, {"select-all", act_select_all},
    {"invert-selection", act_invert_selection}, {"undo", act_undo}, {"redo", act_redo}, {"star", act_star},
    {"bookmark", act_bookmark}, {"properties", act_properties}, {"quick-look", act_quick_look},
    {"compress", act_compress}, {"extract-here", act_extract_here}, {"extract-to", act_extract_to},
    {"connect", act_connect}, {"close", act_close_window}, {"about", act_about},
    {"sidebar", act_sidebar, NULL, "true"},
};

static void enable(FilesWindow *win, const char *name, gboolean on) {
    GAction *a = g_action_map_lookup_action(G_ACTION_MAP(win->window), name);
    if (a) g_simple_action_set_enabled(G_SIMPLE_ACTION(a), on);
}

static void update_actions(FilesWindow *win) {
    Tab *tab = win->current;
    if (!tab) return;
    GList *infos = NULL;
    GList *files = tab_selection(tab, &infos);
    int n = (int)g_list_length(files);
    gboolean folder = tab_folder(tab) != NULL, trash = in_trash(tab);
    gboolean writable = folder;
    enable(win, "back", tab->back != NULL);
    enable(win, "forward", tab->forward != NULL);
    enable(win, "up", tab->location && !tab->virtual_kind);
    enable(win, "open", n > 0);
    enable(win, "open-tab", n > 0);
    enable(win, "open-window", n > 0);
    enable(win, "open-with-other", n > 0);
    enable(win, "cut", n > 0 && !tab->virtual_kind);
    enable(win, "copy", n > 0);
    enable(win, "paste", writable);
    enable(win, "duplicate", n > 0 && writable && !trash);
    enable(win, "make-link", n > 0 && writable && !trash);
    enable(win, "move-to", n > 0);
    enable(win, "copy-to", n > 0);
    enable(win, "rename", n > 0 && !trash);
    enable(win, "trash", n > 0);
    enable(win, "delete", n > 0);
    enable(win, "restore", n > 0 && trash);
    enable(win, "new-folder", writable);
    enable(win, "new-document", writable);
    enable(win, "compress", n > 0 && writable && !trash);
    enable(win, "undo", ops_can_undo());
    enable(win, "redo", ops_can_redo());
    enable(win, "star", n > 0 && !trash);
    enable(win, "quick-look", n > 0);
    enable(win, "open-location", n > 0 && (tab->virtual_kind || tab->query));
    g_list_free_full(files, g_object_unref);
    g_list_free_full(infos, g_object_unref);
}

void files_window_reload_all(void) {
    for (GList *w = windows; w; w = w->next) {
        FilesWindow *win = w->data;
        update_actions(win);
        for (guint i = 0; i < win->tabs->len; i++) {
            Tab *t = win->tabs->pdata[i];
            if (t->active) gtk_widget_queue_draw(t->active);
        }
    }
}

void files_window_thumb_ready(GFile *file) {
    for (GList *w = windows; w; w = w->next) {
        FilesWindow *win = w->data;
        for (guint i = 0; i < win->tabs->len; i++) view_refresh_file(win->tabs->pdata[i], file);
    }
}

/* ---- context menus ---- */
static GMenu *templates_menu(void) {
    GMenu *m = g_menu_new();
    GMenuItem *empty = g_menu_item_new("Empty Document", NULL);
    g_menu_item_set_action_and_target(empty, "win.new-document", "s", "");
    g_menu_append_item(m, empty);
    g_object_unref(empty);
    const char *dir = g_get_user_special_dir(G_USER_DIRECTORY_TEMPLATES);
    g_autoptr(GDir) d = dir ? g_dir_open(dir, 0, NULL) : NULL;
    const char *name;
    int n = 0;
    while (d && (name = g_dir_read_name(d)) && n < 20) {
        if (name[0] == '.') continue;
        g_autofree char *path = g_build_filename(dir, name, NULL);
        if (!g_file_test(path, G_FILE_TEST_IS_REGULAR)) continue;
        GMenuItem *it = g_menu_item_new(name, NULL);
        g_menu_item_set_action_and_target(it, "win.new-document", "s", path);
        g_menu_append_item(m, it);
        g_object_unref(it);
        n++;
    }
    return m;
}

static void section(GMenu *menu, GMenu *sec) {
    if (g_menu_model_get_n_items(G_MENU_MODEL(sec)) > 0) g_menu_append_section(menu, NULL, G_MENU_MODEL(sec));
    g_object_unref(sec);
}

static GMenu *item_menu(Tab *tab, GList *files, GList *infos) {
    GMenu *menu = g_menu_new();
    int n = (int)g_list_length(files);
    gboolean trash = in_trash(tab);
    gboolean all_dirs = TRUE, any_archive = FALSE, single_dir;
    for (GList *i = infos; i; i = i->next) {
        all_dirs = all_dirs && opens_as_folder(i->data);
        any_archive = any_archive || archive_is_archive(i->data, NULL);
    }
    single_dir = n == 1 && all_dirs;
    GMenu *s = g_menu_new();
    if (trash) {
        g_menu_append(s, "Restore From Trash", "win.restore");
        g_menu_append(s, "Delete Permanently…", "win.delete");
        section(menu, s);
        s = g_menu_new();
        g_menu_append(s, "Quick Look", "win.quick-look");
        g_menu_append(s, "Properties", "win.properties");
        section(menu, s);
        return menu;
    }
    g_menu_append(s, "Open", "win.open");
    if (all_dirs) {
        g_menu_append(s, "Open in New Tab", "win.open-tab");
        g_menu_append(s, "Open in New Window", "win.open-window");
    } else {
        g_autoptr(GMenu) with = openwith_menu(files);
        g_menu_append_submenu(s, "Open With", G_MENU_MODEL(with));
    }
    if (tab->virtual_kind || tab->query) g_menu_append(s, "Open Item Location", "win.open-location");
    section(menu, s);
    s = g_menu_new();
    g_menu_append(s, "Quick Look", "win.quick-look");
    if (single_dir) g_menu_append(s, "Open in Terminal", "win.terminal");
    section(menu, s);
    s = g_menu_new();
    if (!tab->virtual_kind) g_menu_append(s, "Cut", "win.cut");
    g_menu_append(s, "Copy", "win.copy");
    if (single_dir) g_menu_append(s, "Paste Into Folder", "win.paste-into");
    section(menu, s);
    s = g_menu_new();
    g_menu_append(s, "Duplicate", "win.duplicate");
    g_menu_append(s, "Make Link", "win.make-link");
    g_menu_append(s, "Move To…", "win.move-to");
    g_menu_append(s, "Copy To…", "win.copy-to");
    g_menu_append(s, n > 1 ? "Rename Items…" : "Rename…", "win.rename");
    section(menu, s);
    s = g_menu_new();
    g_menu_append(s, n > 1 ? "Compress Items…" : "Compress…", "win.compress");
    if (any_archive) {
        g_menu_append(s, "Extract Here", "win.extract-here");
        g_menu_append(s, "Extract To…", "win.extract-to");
    }
    section(menu, s);
    s = g_menu_new();
    gboolean all_starred = TRUE;
    for (GList *f = files; f; f = f->next) all_starred = all_starred && starred_has(f->data);
    g_menu_append(s, all_starred ? "Unstar" : "Star", "win.star");
    if (all_dirs) g_menu_append(s, "Add to Sidebar", "win.bookmark");
    section(menu, s);
    s = g_menu_new();
    g_menu_append(s, "Move to Trash", "win.trash");
    section(menu, s);
    s = g_menu_new();
    g_menu_append(s, "Properties", "win.properties");
    section(menu, s);
    return menu;
}

static GMenu *background_menu(Tab *tab) {
    GMenu *menu = g_menu_new();
    GMenu *s = g_menu_new();
    if (in_trash(tab)) {
        g_menu_append(s, "Empty Trash…", "win.empty-trash");
        section(menu, s);
        return menu;
    }
    if (tab_folder(tab)) {
        g_menu_append(s, "New Folder", "win.new-folder");
        g_autoptr(GMenu) t = templates_menu();
        g_menu_append_submenu(s, "New Document", G_MENU_MODEL(t));
    }
    section(menu, s);
    s = g_menu_new();
    if (tab_folder(tab)) g_menu_append(s, "Paste", "win.paste");
    g_menu_append(s, "Select All", "win.select-all");
    section(menu, s);
    s = g_menu_new();
    g_autoptr(GMenu) view = g_menu_new();
    g_menu_append(view, "Icons", "win.view::grid");
    g_menu_append(view, "List", "win.view::list");
    if (!tab->virtual_kind && !tab->query) g_menu_append(view, "Columns", "win.view::columns");
    g_menu_append_submenu(s, "View As", G_MENU_MODEL(view));
    g_autoptr(GMenu) sort = g_menu_new();
    g_menu_append(sort, "Name", "win.sort::name");
    g_menu_append(sort, "Size", "win.sort::size");
    g_menu_append(sort, "Kind", "win.sort::kind");
    g_menu_append(sort, "Date Modified", "win.sort::modified");
    g_autoptr(GMenu) rev = g_menu_new();
    g_menu_append(rev, "Reversed Order", "win.reverse");
    g_menu_append_section(sort, NULL, G_MENU_MODEL(rev));
    g_menu_append_submenu(s, "Sort By", G_MENU_MODEL(sort));
    g_menu_append(s, "Show Hidden Files", "win.show-hidden");
    section(menu, s);
    s = g_menu_new();
    if (tab_folder(tab)) {
        g_menu_append(s, "Open in Terminal", "win.terminal");
        g_menu_append(s, "Add to Sidebar", "win.bookmark");
        g_menu_append(s, "Properties", "win.properties");
    }
    section(menu, s);
    return menu;
}

static void popover_closed(GtkPopover *p, gpointer data) {
    (void)data;
    g_idle_add(destroy_later, p);
}

void tab_context_menu(Tab *tab, GtkWidget *view, GdkEventButton *event, gboolean on_item) {
    tab->active = view;
    update_actions(tab->win);
    GList *infos = NULL;
    GList *files = on_item ? tab_selection(tab, &infos) : NULL;
    GMenu *model = files ? item_menu(tab, files, infos) : background_menu(tab);
    g_list_free_full(files, g_object_unref);
    g_list_free_full(infos, g_object_unref);
    GtkWidget *pop = gtk_popover_new_from_model(view, G_MENU_MODEL(model));
    g_object_unref(model);
    GdkRectangle r = {0, 0, 1, 1};
    if (event) {
        int x = (int)event->x, y = (int)event->y;
        if (GTK_IS_TREE_VIEW(view) && event->window == gtk_tree_view_get_bin_window(GTK_TREE_VIEW(view)))
            gtk_tree_view_convert_bin_window_to_widget_coords(GTK_TREE_VIEW(view), x, y, &x, &y);
        r.x = x;
        r.y = y;
    } else {
        GtkAllocation a;
        gtk_widget_get_allocation(view, &a);
        r.x = a.width / 2;
        r.y = a.height / 3;
    }
    gtk_popover_set_pointing_to(GTK_POPOVER(pop), &r);
    gtk_popover_set_position(GTK_POPOVER(pop), GTK_POS_BOTTOM);
    gtk_style_context_add_class(gtk_widget_get_style_context(pop), "files-popover");
    g_signal_connect(pop, "closed", G_CALLBACK(popover_closed), NULL);
    gtk_popover_popup(GTK_POPOVER(pop));
}

/* ---- the window ---- */
static void sidebar_open(GFile *location, const char *virtual_kind, gboolean new_tab, gpointer data) {
    FilesWindow *win = data;
    if (new_tab) window_new_tab(win, location, virtual_kind);
    else if (win->current) tab_navigate(win->current, location, virtual_kind, TRUE);
}

static void zoom_changed(GtkRange *r, gpointer data) {
    FilesWindow *win = data;
    int size = (int)gtk_range_get_value(r);
    if (size == win->grid_size) return;
    win->grid_size = size;
    g_settings_set_int(files_settings(), "grid-size", size);
    for (guint i = 0; i < win->tabs->len; i++) view_set_grid_size(win->tabs->pdata[i], size);
}

static gboolean key_press(GtkWidget *w, GdkEventKey *ev, gpointer data) {
    (void)w;
    FilesWindow *win = data;
    GtkWidget *focus = gtk_window_get_focus(GTK_WINDOW(win->window));
    gboolean in_entry = focus && GTK_IS_EDITABLE(focus);
    if (preview_is_open(win) && (ev->keyval == GDK_KEY_Escape || (ev->keyval == GDK_KEY_space && !in_entry))) {
        preview_close(win);
        return TRUE;
    }
    if (in_entry) return FALSE;
    if (ev->keyval == GDK_KEY_space && !(ev->state & (GDK_CONTROL_MASK | GDK_MOD1_MASK)) &&
        win->current && !win->current->typeahead) {
        preview_toggle(win);
        return TRUE;
    }
    if (ev->keyval == GDK_KEY_BackSpace && win->current && !win->current->typeahead) {
        g_action_group_activate_action(G_ACTION_GROUP(win->window), "back", NULL);
        return TRUE;
    }
    if (ev->keyval == GDK_KEY_slash || ev->keyval == GDK_KEY_asciitilde) {
        show_location_entry(win, TRUE);
        gtk_entry_set_text(GTK_ENTRY(win->location_entry), ev->keyval == GDK_KEY_slash ? "/" : "~");
        gtk_editable_set_position(GTK_EDITABLE(win->location_entry), -1);
        return TRUE;
    }
    if (ev->keyval == GDK_KEY_Escape && win->current) {
        if (gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(win->search_button))) {
            gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(win->search_button), FALSE);
            return TRUE;
        }
        view_unselect(win->current);
    }
    return FALSE;
}

static gboolean mouse_buttons(GtkWidget *w, GdkEventButton *ev, gpointer data) {
    (void)w;
    FilesWindow *win = data;
    if (ev->type != GDK_BUTTON_PRESS) return FALSE;
    if (ev->button == 8) g_action_group_activate_action(G_ACTION_GROUP(win->window), "back", NULL);
    else if (ev->button == 9) g_action_group_activate_action(G_ACTION_GROUP(win->window), "forward", NULL);
    else return FALSE;
    return TRUE;
}

static void save_state(FilesWindow *win) {
    GSettings *s = files_settings();
    gboolean max = gtk_window_is_maximized(GTK_WINDOW(win->window));
    g_settings_set_boolean(s, "window-maximized", max);
    if (!max) {
        int w, h;
        gtk_window_get_size(GTK_WINDOW(win->window), &w, &h);
        g_settings_set(s, "window-size", "(ii)", w, h);
    }
    g_settings_set_int(s, "sidebar-width", gtk_paned_get_position(GTK_PANED(win->paned)));
}

static gboolean delete_event(GtkWidget *w, GdkEvent *ev, gpointer data) {
    (void)w;
    (void)ev;
    save_state(data);
    return FALSE;
}

static void destroyed(GtkWidget *w, gpointer data) {
    (void)w;
    FilesWindow *win = data;
    /* The views go first, while their tabs still exist: unsetting a view's model emits selection signals. */
    if (win->pages) gtk_container_foreach(GTK_CONTAINER(win->pages), (GtkCallback)(void (*)(void))gtk_widget_destroy, NULL);
    windows = g_list_remove(windows, win);
    if (win->free_cancel) g_cancellable_cancel(win->free_cancel);
    g_clear_object(&win->free_cancel);
    g_ptr_array_free(win->tabs, TRUE);
    g_list_free_full(win->cut_files, g_object_unref);
    g_free(win);
}

static GtkWidget *tool_button(const char *icon, const char *tooltip, const char *action) {
    GtkWidget *b = gtk_button_new_from_icon_name(icon, GTK_ICON_SIZE_BUTTON);
    gtk_widget_set_tooltip_text(b, tooltip);
    gtk_actionable_set_action_name(GTK_ACTIONABLE(b), action);
    gtk_style_context_add_class(gtk_widget_get_style_context(b), "flat-tool");
    gtk_widget_set_valign(b, GTK_ALIGN_CENTER);
    return b;
}

static GMenuModel *app_menu(void) {
    GMenu *m = g_menu_new();
    GMenu *s = g_menu_new();
    g_menu_append(s, "New Window", "win.new-window");
    g_menu_append(s, "New Tab", "win.new-tab");
    g_menu_append_section(m, NULL, G_MENU_MODEL(s));
    g_object_unref(s);
    s = g_menu_new();
    g_menu_append(s, "Undo", "win.undo");
    g_menu_append(s, "Redo", "win.redo");
    g_menu_append_section(m, NULL, G_MENU_MODEL(s));
    g_object_unref(s);
    s = g_menu_new();
    g_menu_append(s, "Show Hidden Files", "win.show-hidden");
    g_menu_append(s, "Show Sidebar", "win.sidebar");
    g_menu_append(s, "Faster Search (Index Home)", "win.search-index");
    g_menu_append(s, "Reversed Order", "win.reverse");
    g_menu_append_section(m, NULL, G_MENU_MODEL(s));
    g_object_unref(s);
    s = g_menu_new();
    g_menu_append(s, "Connect to Server…", "win.connect");
    g_menu_append(s, "About Stillo Files", "win.about");
    g_menu_append_section(m, NULL, G_MENU_MODEL(s));
    g_object_unref(s);
    return G_MENU_MODEL(m);
}

/* A server or drive went away: tabs showing it go Home, as in Nautilus, instead of a stale listing. */
static void mount_removed(GVolumeMonitor *m, GMount *mount, gpointer data) {
    (void)m;
    (void)data;
    g_autoptr(GFile) root = g_mount_get_root(mount);
    g_autoptr(GFile) home = g_file_new_for_path(g_get_home_dir());
    for (GList *w = windows; w; w = w->next) {
        FilesWindow *win = w->data;
        for (guint i = 0; i < win->tabs->len; i++) {
            Tab *t = win->tabs->pdata[i];
            if (t->location && !t->virtual_kind && (g_file_equal(t->location, root) || g_file_has_prefix(t->location, root)))
                tab_navigate(t, home, NULL, TRUE);
        }
    }
}

FilesWindow *files_window_new(GtkApplication *app, GFile *location) {
    static GVolumeMonitor *volumes;
    if (!volumes) {
        volumes = g_volume_monitor_get();
        g_signal_connect(volumes, "mount-removed", G_CALLBACK(mount_removed), NULL);
    }
    FilesWindow *win = g_new0(FilesWindow, 1);
    GSettings *settings = files_settings();
    win->tabs = g_ptr_array_new();
    win->grid_size = CLAMP(g_settings_get_int(settings, "grid-size"), 32, 160);
    win->list_size = 20;
    win->show_hidden = g_settings_get_boolean(settings, "show-hidden");
    g_autofree char *sort = g_settings_get_string(settings, "sort-key");
    win->sort_key = g_str_equal(sort, "size") ? SORT_SIZE : g_str_equal(sort, "modified") ? SORT_MTIME
                  : g_str_equal(sort, "kind") ? SORT_KIND : SORT_NAME;
    win->sort_desc = g_settings_get_boolean(settings, "sort-descending");

    win->window = gtk_application_window_new(app);
    gtk_window_set_icon_name(GTK_WINDOW(win->window), "org.stillo.Files");
    gtk_style_context_add_class(gtk_widget_get_style_context(win->window), "stillo-files");
    int w = 1060, h = 680;
    g_settings_get(settings, "window-size", "(ii)", &w, &h);
    gtk_window_set_default_size(GTK_WINDOW(win->window), MAX(w, 560), MAX(h, 380));
    if (g_settings_get_boolean(settings, "window-maximized")) gtk_window_maximize(GTK_WINDOW(win->window));
    g_action_map_add_action_entries(G_ACTION_MAP(win->window), entries, G_N_ELEMENTS(entries), win);
    g_autoptr(GAction) index_action = g_settings_create_action(files_settings(), "search-index");
    g_action_map_add_action(G_ACTION_MAP(win->window), index_action);
    g_simple_action_set_state(G_SIMPLE_ACTION(g_action_map_lookup_action(G_ACTION_MAP(win->window), "show-hidden")),
                              g_variant_new_boolean(win->show_hidden));
    g_simple_action_set_state(G_SIMPLE_ACTION(g_action_map_lookup_action(G_ACTION_MAP(win->window), "sort")),
                              g_variant_new_string(sort));
    g_simple_action_set_state(G_SIMPLE_ACTION(g_action_map_lookup_action(G_ACTION_MAP(win->window), "reverse")),
                              g_variant_new_boolean(win->sort_desc));
    g_autofree char *view = g_settings_get_string(settings, "default-view");
    g_simple_action_set_state(G_SIMPLE_ACTION(g_action_map_lookup_action(G_ACTION_MAP(win->window), "view")),
                              g_variant_new_string(view));

    /* title bar */
    win->header = gtk_header_bar_new();
    gtk_header_bar_set_show_close_button(GTK_HEADER_BAR(win->header), TRUE);
    gtk_style_context_add_class(gtk_widget_get_style_context(win->header), "files-bar");
    win->back = tool_button("go-previous-symbolic", "Back", "win.back");
    win->forward = tool_button("go-next-symbolic", "Forward", "win.forward");
    GtkWidget *nav = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 2);
    gtk_box_pack_start(GTK_BOX(nav), win->back, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(nav), win->forward, FALSE, FALSE, 0);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(win->header), nav);

    win->path_stack = gtk_stack_new();
    gtk_stack_set_transition_type(GTK_STACK(win->path_stack), GTK_STACK_TRANSITION_TYPE_CROSSFADE);
    win->path_bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(win->path_bar), "path-bar");
    GtkWidget *crumbs = gtk_event_box_new();
    gtk_container_add(GTK_CONTAINER(crumbs), win->path_bar);
    gtk_widget_set_hexpand(crumbs, TRUE);
    g_signal_connect(crumbs, "button-press-event", G_CALLBACK(path_bar_click), win);
    win->location_entry = gtk_entry_new();
    gtk_style_context_add_class(gtk_widget_get_style_context(win->location_entry), "location");
    gtk_entry_set_placeholder_text(GTK_ENTRY(win->location_entry), "Go to folder or server address");
    g_signal_connect(win->location_entry, "activate", G_CALLBACK(location_activate), win);
    g_signal_connect(win->location_entry, "key-press-event", G_CALLBACK(location_key), win);
    g_signal_connect(win->location_entry, "focus-out-event", G_CALLBACK(location_focus_out), win);
    gtk_stack_add_named(GTK_STACK(win->path_stack), crumbs, "crumbs");
    gtk_stack_add_named(GTK_STACK(win->path_stack), win->location_entry, "entry");
    gtk_widget_set_size_request(win->path_stack, 260, -1);
    gtk_header_bar_set_custom_title(GTK_HEADER_BAR(win->header), gtk_label_new(""));
    gtk_header_bar_pack_start(GTK_HEADER_BAR(win->header), win->path_stack);

    win->menu_button = gtk_menu_button_new();
    gtk_menu_button_set_menu_model(GTK_MENU_BUTTON(win->menu_button), app_menu());
    gtk_button_set_image(GTK_BUTTON(win->menu_button), gtk_image_new_from_icon_name("open-menu-symbolic", GTK_ICON_SIZE_BUTTON));
    gtk_style_context_add_class(gtk_widget_get_style_context(win->menu_button), "flat-tool");
    gtk_widget_set_valign(win->menu_button, GTK_ALIGN_CENTER);
    gtk_header_bar_pack_end(GTK_HEADER_BAR(win->header), win->menu_button);
    win->search_button = gtk_toggle_button_new();
    gtk_button_set_image(GTK_BUTTON(win->search_button), gtk_image_new_from_icon_name("edit-find-symbolic", GTK_ICON_SIZE_BUTTON));
    gtk_widget_set_tooltip_text(win->search_button, "Search (Ctrl+F)");
    gtk_style_context_add_class(gtk_widget_get_style_context(win->search_button), "flat-tool");
    gtk_widget_set_valign(win->search_button, GTK_ALIGN_CENTER);
    g_signal_connect(win->search_button, "toggled", G_CALLBACK(search_toggled), win);
    gtk_header_bar_pack_end(GTK_HEADER_BAR(win->header), win->search_button);
    GtkWidget *switcher = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 2);
    gtk_style_context_add_class(gtk_widget_get_style_context(switcher), "view-switch");
    gtk_widget_set_valign(switcher, GTK_ALIGN_CENTER);
    static const char *const icons[] = {"view-grid-symbolic", "view-list-symbolic", "stillo-view-columns-symbolic"};
    static const char *const tips[] = {"Icons (Ctrl+1)", "List (Ctrl+2)", "Columns (Ctrl+3)"};
    for (int i = 0; i < 3; i++) {
        win->view_buttons[i] = gtk_toggle_button_new();
        gtk_button_set_image(GTK_BUTTON(win->view_buttons[i]), gtk_image_new_from_icon_name(icons[i], GTK_ICON_SIZE_BUTTON));
        gtk_widget_set_tooltip_text(win->view_buttons[i], tips[i]);
        g_signal_connect(win->view_buttons[i], "toggled", G_CALLBACK(view_button_toggled), win);
        gtk_box_pack_start(GTK_BOX(switcher), win->view_buttons[i], FALSE, FALSE, 0);
    }
    gtk_header_bar_pack_end(GTK_HEADER_BAR(win->header), switcher);
    win->ops = ops_button_new();
    gtk_widget_set_valign(win->ops, GTK_ALIGN_CENTER);
    gtk_header_bar_pack_end(GTK_HEADER_BAR(win->header), win->ops);
    gtk_window_set_titlebar(GTK_WINDOW(win->window), win->header);

    /* body */
    win->paned = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL);
    win->sidebar = sidebar_new(GTK_WINDOW(win->window), sidebar_open, win);
    gtk_paned_pack1(GTK_PANED(win->paned), win->sidebar, FALSE, FALSE);
    gtk_paned_set_position(GTK_PANED(win->paned), CLAMP(g_settings_get_int(settings, "sidebar-width"), 150, 400));

    GtkWidget *main = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    win->search_revealer = gtk_revealer_new();
    GtkWidget *sbar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_style_context_add_class(gtk_widget_get_style_context(sbar), "search-bar");
    win->search_entry = gtk_search_entry_new();
    gtk_style_context_add_class(gtk_widget_get_style_context(win->search_entry), "search");
    gtk_entry_set_placeholder_text(GTK_ENTRY(win->search_entry), "Search by name");
    gtk_widget_set_hexpand(win->search_entry, TRUE);
    g_signal_connect(win->search_entry, "changed", G_CALLBACK(search_changed), win);
    g_signal_connect(win->search_entry, "key-press-event", G_CALLBACK(search_key), win);
    GtkWidget *here = gtk_radio_button_new_with_label(NULL, "This Folder");
    GtkWidget *home = gtk_radio_button_new_with_label_from_widget(GTK_RADIO_BUTTON(here), "Home");
    gtk_toggle_button_set_mode(GTK_TOGGLE_BUTTON(here), FALSE);
    gtk_toggle_button_set_mode(GTK_TOGGLE_BUTTON(home), FALSE);
    gtk_style_context_add_class(gtk_widget_get_style_context(here), "scope");
    gtk_style_context_add_class(gtk_widget_get_style_context(home), "scope");
    g_signal_connect(home, "toggled", G_CALLBACK(search_scope_toggled), win);
    g_object_set_data(G_OBJECT(win->search_revealer), "home", home);
    gtk_box_pack_start(GTK_BOX(sbar), win->search_entry, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(sbar), here, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(sbar), home, FALSE, FALSE, 0);
    gtk_container_add(GTK_CONTAINER(win->search_revealer), sbar);
    gtk_box_pack_start(GTK_BOX(main), win->search_revealer, FALSE, FALSE, 0);

    win->tab_revealer = gtk_revealer_new();
    gtk_revealer_set_transition_duration(GTK_REVEALER(win->tab_revealer), 150);
    GtkWidget *strip = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_style_context_add_class(gtk_widget_get_style_context(strip), "tab-strip");
    win->tab_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    gtk_box_set_homogeneous(GTK_BOX(win->tab_box), TRUE);
    gtk_box_pack_start(GTK_BOX(strip), win->tab_box, TRUE, TRUE, 0);
    GtkWidget *add = gtk_button_new_from_icon_name("list-add-symbolic", GTK_ICON_SIZE_MENU);
    gtk_style_context_add_class(gtk_widget_get_style_context(add), "add-tab");
    gtk_actionable_set_action_name(GTK_ACTIONABLE(add), "win.new-tab");
    gtk_widget_set_tooltip_text(add, "New Tab (Ctrl+T)");
    gtk_box_pack_end(GTK_BOX(strip), add, FALSE, FALSE, 0);
    gtk_container_add(GTK_CONTAINER(win->tab_revealer), strip);
    gtk_box_pack_start(GTK_BOX(main), win->tab_revealer, FALSE, FALSE, 0);

    win->pages = gtk_stack_new();
    win->overlay = gtk_overlay_new();
    gtk_container_add(GTK_CONTAINER(win->overlay), win->pages);
    gtk_box_pack_start(GTK_BOX(main), win->overlay, TRUE, TRUE, 0);

    GtkWidget *status = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_style_context_add_class(gtk_widget_get_style_context(status), "status-bar");
    win->status_label = gtk_label_new("");
    win->status_free = gtk_label_new("");
    win->zoom = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 32, 160, 16);
    gtk_scale_set_draw_value(GTK_SCALE(win->zoom), FALSE);
    gtk_range_set_value(GTK_RANGE(win->zoom), win->grid_size);
    gtk_widget_set_tooltip_text(win->zoom, "Icon size");
    g_signal_connect(win->zoom, "value-changed", G_CALLBACK(zoom_changed), win);
    gtk_box_pack_start(GTK_BOX(status), win->status_label, FALSE, FALSE, 0);
    gtk_box_set_center_widget(GTK_BOX(status), win->status_free);
    gtk_box_pack_end(GTK_BOX(status), win->zoom, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(main), status, FALSE, FALSE, 0);
    gtk_paned_pack2(GTK_PANED(win->paned), main, TRUE, FALSE);
    gtk_container_add(GTK_CONTAINER(win->window), win->paned);

    g_signal_connect(win->window, "key-press-event", G_CALLBACK(key_press), win);
    g_signal_connect(win->window, "button-press-event", G_CALLBACK(mouse_buttons), win);
    g_signal_connect(win->window, "delete-event", G_CALLBACK(delete_event), win);
    g_signal_connect(win->window, "destroy", G_CALLBACK(destroyed), win);
    windows = g_list_append(windows, win);
    gtk_widget_show_all(win->window);

    g_autoptr(GFile) home_dir = g_file_new_for_path(g_get_home_dir());
    Tab *tab = tab_new(win, location ? location : home_dir, NULL);
    switch_tab(win, tab);
    GAction *sort_action = g_action_map_lookup_action(G_ACTION_MAP(win->window), "sort");
    g_autoptr(GVariant) state = g_action_get_state(sort_action);
    act_sort(G_SIMPLE_ACTION(sort_action), state, win);
    return win;
}

void files_window_open(FilesWindow *win, GFile *location, gboolean new_tab) {
    if (new_tab || !win->current) window_new_tab(win, location, NULL);
    else tab_navigate(win->current, location, NULL, TRUE);
}

void files_window_present(FilesWindow *win, const char *startup_id) {
    if (startup_id && *startup_id) gtk_window_set_startup_id(GTK_WINDOW(win->window), startup_id);
    gtk_window_present_with_time(GTK_WINDOW(win->window), GDK_CURRENT_TIME);
}
