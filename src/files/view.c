// The three ways to look at a folder: icons (GtkIconView), a list (GtkTreeView) and columns (one GtkTreeView per
// folder, Finder style, with a preview of the selected file at the end). Selection, dragging, dropping,
// type-ahead and spring-loaded folders are shared.
#include "window.h"
#include <string.h>

static const GtkTargetEntry drag_targets[] = {
    {"text/uri-list", 0, 0},
    {"x-special/gnome-icon-list", 0, 1},
};

#define IS_TREE(w) GTK_IS_TREE_VIEW(w)

GtkTreeModel *view_model(GtkWidget *view) {
    if (!view) return NULL;
    return IS_TREE(view) ? gtk_tree_view_get_model(GTK_TREE_VIEW(view)) : gtk_icon_view_get_model(GTK_ICON_VIEW(view));
}

GList *view_selected_paths(GtkWidget *view) {
    if (!view) return NULL;
    GList *paths = IS_TREE(view)
        ? gtk_tree_selection_get_selected_rows(gtk_tree_view_get_selection(GTK_TREE_VIEW(view)), NULL)
        : gtk_icon_view_get_selected_items(GTK_ICON_VIEW(view));
    return g_list_sort(paths, (GCompareFunc)gtk_tree_path_compare);
}

static GtkTreePath *path_at(GtkWidget *view, int x, int y) {
    GtkTreePath *path = NULL;
    if (IS_TREE(view)) {
        GtkTreeViewColumn *col = NULL;
        int cx, cy;
        if (!gtk_tree_view_get_path_at_pos(GTK_TREE_VIEW(view), x, y, &path, &col, &cx, &cy)) return NULL;
        /* Rows are wide: only the name and icon count as the item, as in Finder, so drags start on names and
         * rubber bands start in the empty space of a row. */
        return path;
    }
    return gtk_icon_view_get_path_at_pos(GTK_ICON_VIEW(view), x, y);
}

static gboolean is_selected(GtkWidget *view, GtkTreePath *path) {
    return IS_TREE(view) ? gtk_tree_selection_path_is_selected(gtk_tree_view_get_selection(GTK_TREE_VIEW(view)), path)
                         : gtk_icon_view_path_is_selected(GTK_ICON_VIEW(view), path);
}

static void unselect_all(GtkWidget *view) {
    if (IS_TREE(view)) gtk_tree_selection_unselect_all(gtk_tree_view_get_selection(GTK_TREE_VIEW(view)));
    else gtk_icon_view_unselect_all(GTK_ICON_VIEW(view));
}

static void select_path(GtkWidget *view, GtkTreePath *path, gboolean on) {
    if (IS_TREE(view)) {
        GtkTreeSelection *s = gtk_tree_view_get_selection(GTK_TREE_VIEW(view));
        if (on) gtk_tree_selection_select_path(s, path);
        else gtk_tree_selection_unselect_path(s, path);
    } else {
        if (on) gtk_icon_view_select_path(GTK_ICON_VIEW(view), path);
        else gtk_icon_view_unselect_path(GTK_ICON_VIEW(view), path);
    }
}

static void set_cursor(GtkWidget *view, GtkTreePath *path) {
    if (IS_TREE(view)) {
        /* set_cursor would select; keep the selection as it is. */
        GtkTreeSelection *s = gtk_tree_view_get_selection(GTK_TREE_VIEW(view));
        GList *keep = gtk_tree_selection_get_selected_rows(s, NULL);
        gtk_tree_view_set_cursor(GTK_TREE_VIEW(view), path, NULL, FALSE);
        gtk_tree_selection_unselect_all(s);
        for (GList *l = keep; l; l = l->next) gtk_tree_selection_select_path(s, l->data);
        g_list_free_full(keep, (GDestroyNotify)gtk_tree_path_free);
    } else {
        gtk_icon_view_set_cursor(GTK_ICON_VIEW(view), path, NULL, FALSE);
    }
}

static GtkTreePath *get_cursor(GtkWidget *view) {
    GtkTreePath *path = NULL;
    if (IS_TREE(view)) gtk_tree_view_get_cursor(GTK_TREE_VIEW(view), &path, NULL);
    else gtk_icon_view_get_cursor(GTK_ICON_VIEW(view), &path, NULL);
    return path;
}

static void scroll_to(GtkWidget *view, GtkTreePath *path) {
    if (IS_TREE(view)) gtk_tree_view_scroll_to_cell(GTK_TREE_VIEW(view), path, NULL, FALSE, 0, 0);
    else gtk_icon_view_scroll_to_path(GTK_ICON_VIEW(view), path, FALSE, 0, 0);
}

static void select_only(GtkWidget *view, GtkTreePath *path) {
    unselect_all(view);
    select_path(view, path, TRUE);
    set_cursor(view, path);
}

gboolean view_cell_rect(GtkWidget *view, GtkTreePath *path, GdkRectangle *rect) {
    if (IS_TREE(view)) {
        GtkTreeViewColumn *col = gtk_tree_view_get_column(GTK_TREE_VIEW(view), 0);
        gtk_tree_view_get_cell_area(GTK_TREE_VIEW(view), path, col, rect);
        int wx, wy;
        gtk_tree_view_convert_bin_window_to_widget_coords(GTK_TREE_VIEW(view), rect->x, rect->y, &wx, &wy);
        rect->x = wx;
        rect->y = wy;
        rect->width = MIN(rect->width, 320);
        return rect->height > 0;
    }
    GList *cells = gtk_cell_layout_get_cells(GTK_CELL_LAYOUT(view));
    GtkCellRenderer *text = g_list_length(cells) > 1 ? g_list_nth_data(cells, 1) : NULL;
    g_list_free(cells);
    return gtk_icon_view_get_cell_rect(GTK_ICON_VIEW(view), path, text, rect);
}

void view_scroll_to_cursor(Tab *tab) {
    if (!tab->active) return;
    GtkTreePath *p = get_cursor(tab->active);
    if (p) {
        scroll_to(tab->active, p);
        gtk_tree_path_free(p);
    }
}

void view_focus(Tab *tab) {
    if (tab->active && gtk_widget_get_mapped(tab->active)) gtk_widget_grab_focus(tab->active);
}

/* ---- drawing cells ---- */
static void icon_cell(GtkCellLayout *layout, GtkCellRenderer *cell, GtkTreeModel *model, GtkTreeIter *iter,
                      gpointer data) {
    GtkWidget *view = GTK_WIDGET(layout);
    if (!GTK_IS_WIDGET(layout)) view = data;
    Tab *tab = g_object_get_data(G_OBJECT(view), "tab");
    GFile *file = NULL;
    GFileInfo *info = NULL;
    GIcon *icon = NULL;
    gboolean dim = FALSE;
    gtk_tree_model_get(model, iter, COL_FILE, &file, COL_INFO, &info, COL_GICON, &icon, COL_DIM, &dim, -1);
    int size = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(view), "icon-size"));
    if (size <= 0) size = tab->win->grid_size;
    cairo_surface_t *s = icon_surface(view, file, info, icon, size, size >= 20);
    g_object_set(cell, "surface", s, "sensitive", !dim, NULL);
    if (s) cairo_surface_destroy(s);
    g_clear_object(&file);
    g_clear_object(&info);
    g_clear_object(&icon);
}

static void tree_icon_cell(GtkTreeViewColumn *col, GtkCellRenderer *cell, GtkTreeModel *model, GtkTreeIter *iter,
                           gpointer data) {
    (void)col;
    icon_cell(data, cell, model, iter, data);
}

static void name_cell(GtkTreeViewColumn *col, GtkCellRenderer *cell, GtkTreeModel *model, GtkTreeIter *iter,
                      gpointer data) {
    (void)col;
    (void)data;
    g_autofree char *name = NULL;
    gboolean dim = FALSE;
    gtk_tree_model_get(model, iter, COL_NAME, &name, COL_DIM, &dim, -1);
    g_object_set(cell, "text", name, "sensitive", !dim, NULL);
}

static void star_cell(GtkTreeViewColumn *col, GtkCellRenderer *cell, GtkTreeModel *model, GtkTreeIter *iter,
                      gpointer data) {
    (void)col;
    (void)data;
    GFile *file = NULL;
    gtk_tree_model_get(model, iter, COL_FILE, &file, -1);
    gboolean on = file && starred_has(file);
    /* A symbolic icon would take the row's text colour (black); stars are gold, as in the Starred sidebar row. */
    static GdkPixbuf *gold;
    if (on && !gold) {
        GtkIconInfo *info = gtk_icon_theme_lookup_icon(gtk_icon_theme_get_default(), "starred-symbolic", 16, 0);
        GdkRGBA c = {0.96, 0.69, 0.0, 1.0};
        if (info) gold = gtk_icon_info_load_symbolic(info, &c, NULL, NULL, NULL, NULL, NULL);
        g_clear_object(&info);
    }
    /* Always visible with a fixed width: the fixed-size column measures its cells once, on rows without stars. */
    if (gold) g_object_set(cell, "pixbuf", on ? gold : NULL, NULL);
    else g_object_set(cell, "icon-name", on ? "starred-symbolic" : NULL, NULL);
    g_clear_object(&file);
}

static void chevron_cell(GtkTreeViewColumn *col, GtkCellRenderer *cell, GtkTreeModel *model, GtkTreeIter *iter,
                         gpointer data) {
    (void)col;
    (void)data;
    gboolean dir = FALSE;
    gtk_tree_model_get(model, iter, COL_IS_DIR, &dir, -1);
    g_object_set(cell, "icon-name", dir ? "go-next-symbolic" : NULL, NULL);
}

static void size_cell(GtkTreeViewColumn *col, GtkCellRenderer *cell, GtkTreeModel *model, GtkTreeIter *iter,
                      gpointer data) {
    (void)col;
    (void)data;
    gint64 size;
    gboolean dir;
    gtk_tree_model_get(model, iter, COL_SIZE, &size, COL_IS_DIR, &dir, -1);
    g_autofree char *t = dir ? g_strdup("—") : format_size(size);
    g_object_set(cell, "text", t, NULL);
}

static void date_cell(GtkTreeViewColumn *col, GtkCellRenderer *cell, GtkTreeModel *model, GtkTreeIter *iter,
                      gpointer data) {
    (void)col;
    (void)data;
    gint64 t;
    gtk_tree_model_get(model, iter, COL_MTIME, &t, -1);
    g_autofree char *s = format_date(t);
    g_object_set(cell, "text", s, NULL);
}

static void grid_text_cell(GtkCellLayout *layout, GtkCellRenderer *cell, GtkTreeModel *model, GtkTreeIter *iter,
                           gpointer data) {
    (void)data;
    Tab *tab = g_object_get_data(G_OBJECT(layout), "tab");
    g_autofree char *name = NULL;
    gboolean dim = FALSE;
    gtk_tree_model_get(model, iter, COL_NAME, &name, COL_DIM, &dim, -1);
    /* Two lines at most: shorten long names in the middle, keeping the extension. */
    int max = MAX(16, (tab->win->grid_size + 36) / 7 * 2);
    glong len = name ? g_utf8_strlen(name, -1) : 0;
    if (len > max) {
        int keep_end = MIN(10, max / 3);
        g_autofree char *head = g_utf8_substring(name, 0, max - keep_end - 1);
        g_autofree char *tail = g_utf8_substring(name, len - keep_end, len);
        g_free(name);
        name = g_strconcat(head, "…", tail, NULL);
    }
    g_object_set(cell, "text", name, "sensitive", !dim, NULL);
}

/* ---- selection and pointer ---- */
static void selection_changed(GtkWidget *view, gpointer data) {
    (void)view;
    tab_selection_changed(data);
}

static void tree_selection_changed(GtkTreeSelection *sel, gpointer data) {
    selection_changed(GTK_WIDGET(gtk_tree_selection_get_tree_view(sel)), data);
}

static void activate_selection(Tab *tab, GtkWidget *view, int how) {
    tab->active = view;
    GList *infos = NULL;
    GList *files = tab_selection(tab, &infos);
    tab_activate(tab, files, infos, how);
    g_list_free_full(files, g_object_unref);
    g_list_free_full(infos, g_object_unref);
}

static void row_activated(GtkTreeView *view, GtkTreePath *path, GtkTreeViewColumn *col, gpointer data) {
    (void)path;
    (void)col;
    activate_selection(data, GTK_WIDGET(view), 0);
}

static void item_activated(GtkIconView *view, GtkTreePath *path, gpointer data) {
    (void)path;
    activate_selection(data, GTK_WIDGET(view), 0);
}

static gboolean is_column_view(GtkWidget *view) { return g_object_get_data(G_OBJECT(view), "column") != NULL; }

static gboolean button_press(GtkWidget *view, GdkEventButton *ev, gpointer data) {
    Tab *tab = data;
    if (IS_TREE(view) && ev->window != gtk_tree_view_get_bin_window(GTK_TREE_VIEW(view))) return FALSE;
    tab->active = view;
    /* We take every primary press (for Finder-like selection and drags), so the views never see a whole double
     * click: GTK's own 2BUTTON_PRESS handling is not reliable after that, notably on Wayland. Count clicks here. */
    if (ev->type != GDK_BUTTON_PRESS) return ev->button == GDK_BUTTON_PRIMARY;
    gtk_widget_grab_focus(view);
    g_clear_pointer(&tab->press_path, gtk_tree_path_free);
    GtkTreePath *path = path_at(view, (int)ev->x, (int)ev->y);
    gboolean ctrl = (ev->state & GDK_CONTROL_MASK) != 0, shift = (ev->state & GDK_SHIFT_MASK) != 0;
    if (ev->button == GDK_BUTTON_SECONDARY) {
        if (path && !is_selected(view, path)) select_only(view, path);
        if (!path) unselect_all(view);
        tab_context_menu(tab, view, ev, path != NULL);
        if (path) gtk_tree_path_free(path);
        return TRUE;
    }
    if (ev->button == GDK_BUTTON_MIDDLE && path) {
        select_only(view, path);
        activate_selection(tab, view, 1);
        gtk_tree_path_free(path);
        return TRUE;
    }
    if (ev->button != GDK_BUTTON_PRIMARY) {
        if (path) gtk_tree_path_free(path);
        return FALSE;
    }
    if (!path) {
        if (!ctrl && !shift) unselect_all(view);
        g_clear_pointer(&tab->click_path, gtk_tree_path_free);
        return FALSE; /* rubber band */
    }
    int dc_time = 400, dc_dist = 5;
    g_object_get(gtk_widget_get_settings(view), "gtk-double-click-time", &dc_time, "gtk-double-click-distance",
                 &dc_dist, NULL);
    gboolean second = !ctrl && !shift && tab->click_path && gtk_tree_path_compare(tab->click_path, path) == 0 &&
                      tab->click_view == view && ev->time - tab->click_time <= (guint32)dc_time &&
                      ABS((int)ev->x - tab->click_x) <= dc_dist * 2 && ABS((int)ev->y - tab->click_y) <= dc_dist * 2;
    g_clear_pointer(&tab->click_path, gtk_tree_path_free);
    if (second) {
        select_only(view, path);
        g_clear_pointer(&tab->press_path, gtk_tree_path_free);
        g_object_set_data(G_OBJECT(view), "drag-path", NULL);
        gtk_tree_path_free(path);
        activate_selection(tab, view, 0);
        return TRUE;
    }
    tab->click_path = gtk_tree_path_copy(path);
    tab->click_view = view;
    tab->click_time = ev->time;
    tab->click_x = (int)ev->x;
    tab->click_y = (int)ev->y;
    tab->press_x = (int)ev->x;
    tab->press_y = (int)ev->y;
    tab->dragging = FALSE;
    if (shift) {
        GtkTreePath *cursor = get_cursor(view);
        if (!ctrl) unselect_all(view);
        if (cursor) {
            int a = gtk_tree_path_get_indices(cursor)[0], b = gtk_tree_path_get_indices(path)[0];
            for (int i = MIN(a, b); i <= MAX(a, b); i++) {
                GtkTreePath *p = gtk_tree_path_new_from_indices(i, -1);
                select_path(view, p, TRUE);
                gtk_tree_path_free(p);
            }
            gtk_tree_path_free(cursor);
        } else {
            select_path(view, path, TRUE);
        }
    } else if (ctrl) {
        select_path(view, path, !is_selected(view, path));
        set_cursor(view, path);
    } else if (is_selected(view, path)) {
        /* Keep the selection for a drag; a plain click selects only this on release. */
        tab->press_path = gtk_tree_path_copy(path);
        set_cursor(view, path);
    } else {
        select_only(view, path);
    }
    g_object_set_data_full(G_OBJECT(view), "drag-path", path, (GDestroyNotify)gtk_tree_path_free);
    return TRUE;
}

static gboolean button_release(GtkWidget *view, GdkEventButton *ev, gpointer data) {
    Tab *tab = data;
    if (ev->button == GDK_BUTTON_PRIMARY) {
        if (tab->press_path && !tab->dragging) select_only(view, tab->press_path);
        g_clear_pointer(&tab->press_path, gtk_tree_path_free);
        g_object_set_data(G_OBJECT(view), "drag-path", NULL);
    }
    return FALSE;
}

static gboolean motion(GtkWidget *view, GdkEventMotion *ev, gpointer data) {
    Tab *tab = data;
    if (!(ev->state & GDK_BUTTON1_MASK) || tab->dragging || !g_object_get_data(G_OBJECT(view), "drag-path"))
        return FALSE;
    if (!gtk_drag_check_threshold(view, tab->press_x, tab->press_y, (int)ev->x, (int)ev->y)) return FALSE;
    tab->dragging = TRUE;
    GtkTargetList *targets = gtk_target_list_new(drag_targets, 1);
    gtk_target_list_add_text_targets(targets, 2);
    int wx = tab->press_x, wy = tab->press_y;
    if (IS_TREE(view))
        gtk_tree_view_convert_bin_window_to_widget_coords(GTK_TREE_VIEW(view), tab->press_x, tab->press_y, &wx, &wy);
    GdkDragContext *ctx = gtk_drag_begin_with_coordinates(view, targets, GDK_ACTION_COPY | GDK_ACTION_MOVE |
                                                          GDK_ACTION_LINK | GDK_ACTION_ASK, 1, (GdkEvent *)ev, wx, wy);
    gtk_target_list_unref(targets);
    GList *paths = view_selected_paths(view);
    GtkTreeModel *model = view_model(view);
    GtkTreeIter iter;
    if (paths && gtk_tree_model_get_iter(model, &iter, paths->data)) {
        GIcon *icon = NULL;
        gtk_tree_model_get(model, &iter, COL_GICON, &icon, -1);
        if (icon) gtk_drag_set_icon_gicon(ctx, icon, -8, -8);
        g_clear_object(&icon);
    }
    g_list_free_full(paths, (GDestroyNotify)gtk_tree_path_free);
    return TRUE;
}

static void drag_data_get(GtkWidget *view, GdkDragContext *ctx, GtkSelectionData *sel, guint info, guint time,
                          gpointer data) {
    (void)ctx;
    (void)time;
    Tab *tab = data;
    tab->active = view;
    GList *files = tab_selection(tab, NULL);
    GPtrArray *uris = g_ptr_array_new_with_free_func(g_free);
    GString *text = g_string_new(NULL);
    for (GList *l = files; l; l = l->next) {
        g_ptr_array_add(uris, g_file_get_uri(l->data));
        g_autofree char *p = g_file_get_parse_name(l->data);
        g_string_append_printf(text, "%s%s", text->len ? "\n" : "", p);
    }
    g_ptr_array_add(uris, NULL);
    if (info == 2) gtk_selection_data_set_text(sel, text->str, -1);
    else gtk_selection_data_set_uris(sel, (char **)uris->pdata);
    g_string_free(text, TRUE);
    g_ptr_array_unref(uris);
    g_list_free_full(files, g_object_unref);
}

static void drag_end(GtkWidget *view, GdkDragContext *ctx, gpointer data) {
    (void)ctx;
    Tab *tab = data;
    tab->dragging = FALSE;
    g_clear_pointer(&tab->press_path, gtk_tree_path_free);
    g_object_set_data(G_OBJECT(view), "drag-path", NULL);
}

/* ---- dropping ---- */
static GFile *drop_dir_at(Tab *tab, GtkWidget *view, int x, int y, GtkTreePath **highlight) {
    int bx = x, by = y;
    if (IS_TREE(view)) gtk_tree_view_convert_widget_to_bin_window_coords(GTK_TREE_VIEW(view), x, y, &bx, &by);
    GtkTreePath *path = path_at(view, bx, by);
    if (path) {
        GtkTreeIter iter;
        GtkTreeModel *model = view_model(view);
        gboolean dir = FALSE;
        GFile *file = NULL;
        if (gtk_tree_model_get_iter(model, &iter, path)) gtk_tree_model_get(model, &iter, COL_IS_DIR, &dir, COL_FILE, &file, -1);
        if (dir && file) {
            *highlight = path;
            return file;
        }
        g_clear_object(&file);
        gtk_tree_path_free(path);
    }
    *highlight = NULL;
    Column *col = g_object_get_data(G_OBJECT(view), "column");
    if (col) return g_object_ref(dir_location(col->dir));
    GFile *f = tab_folder(tab);
    return f ? g_object_ref(f) : NULL;
}

static void set_highlight(GtkWidget *view, GtkTreePath *path) {
    if (IS_TREE(view)) gtk_tree_view_set_drag_dest_row(GTK_TREE_VIEW(view), path, GTK_TREE_VIEW_DROP_INTO_OR_BEFORE);
    else gtk_icon_view_set_drag_dest_item(GTK_ICON_VIEW(view), path, GTK_ICON_VIEW_DROP_INTO);
}

static gboolean spring_open(gpointer data) {
    Tab *tab = data;
    tab->spring_timeout = 0;
    if (!tab->spring_path || !tab->active) return G_SOURCE_REMOVE;
    GtkTreeModel *model = view_model(tab->active);
    GtkTreeIter iter;
    GFile *file = NULL;
    if (gtk_tree_model_get_iter(model, &iter, tab->spring_path)) gtk_tree_model_get(model, &iter, COL_FILE, &file, -1);
    if (file) tab_navigate(tab, file, NULL, TRUE);
    g_clear_object(&file);
    return G_SOURCE_REMOVE;
}

static void spring_cancel(Tab *tab) {
    if (tab->spring_timeout) g_source_remove(tab->spring_timeout);
    tab->spring_timeout = 0;
    g_clear_pointer(&tab->spring_path, gtk_tree_path_free);
}

static gboolean drag_motion(GtkWidget *view, GdkDragContext *ctx, int x, int y, guint time, gpointer data) {
    Tab *tab = data;
    GtkTreePath *hl = NULL;
    g_autoptr(GFile) target = drop_dir_at(tab, view, x, y, &hl);
    set_highlight(view, hl);
    /* Hovering on a folder opens it, so files can be dropped deeper. */
    if (hl && (!tab->spring_path || gtk_tree_path_compare(hl, tab->spring_path) != 0) &&
        gtk_drag_get_source_widget(ctx) != view) {
        spring_cancel(tab);
        tab->spring_path = gtk_tree_path_copy(hl);
        tab->active = view;
        tab->spring_timeout = g_timeout_add(1100, spring_open, tab);
    } else if (!hl) {
        spring_cancel(tab);
    }
    if (hl) gtk_tree_path_free(hl);
    GList *files = g_object_get_data(G_OBJECT(ctx), "stillo-files");
    if (!target) {
        gdk_drag_status(ctx, 0, time);
        return TRUE;
    }
    if (!files && !g_object_get_data(G_OBJECT(ctx), "stillo-asked")) {
        g_object_set_data(G_OBJECT(ctx), "stillo-asked", GINT_TO_POINTER(1));
        GdkAtom atom = gtk_drag_dest_find_target(view, ctx, NULL);
        if (atom != GDK_NONE) gtk_drag_get_data(view, ctx, atom, time);
        gdk_drag_status(ctx, gdk_drag_context_get_suggested_action(ctx), time);
        return TRUE;
    }
    gdk_drag_status(ctx, tab_drop_action(target, files, ctx), time);
    return TRUE;
}

static void drag_leave(GtkWidget *view, GdkDragContext *ctx, guint time, gpointer data) {
    (void)ctx;
    (void)time;
    set_highlight(view, NULL);
    spring_cancel(data);
}

static gboolean drag_drop(GtkWidget *view, GdkDragContext *ctx, int x, int y, guint time, gpointer data) {
    (void)data;
    g_object_set_data(G_OBJECT(ctx), "stillo-drop", GINT_TO_POINTER(1));
    g_object_set_data(G_OBJECT(ctx), "stillo-x", GINT_TO_POINTER(x));
    g_object_set_data(G_OBJECT(ctx), "stillo-y", GINT_TO_POINTER(y));
    GdkAtom atom = gtk_drag_dest_find_target(view, ctx, NULL);
    if (atom == GDK_NONE) return FALSE;
    gtk_drag_get_data(view, ctx, atom, time);
    return TRUE;
}

static void free_files(gpointer list) { g_list_free_full(list, g_object_unref); }

GList *uris_to_files(char **uris) {
    GList *files = NULL;
    for (char **u = uris; u && *u; u++) files = g_list_append(files, g_file_new_for_uri(*u));
    return files;
}

static void drag_data_received(GtkWidget *view, GdkDragContext *ctx, int x, int y, GtkSelectionData *sel, guint info,
                               guint time, gpointer data) {
    (void)info;
    Tab *tab = data;
    g_auto(GStrv) uris = gtk_selection_data_get_uris(sel);
    GList *files = uris_to_files(uris);
    if (!g_object_get_data(G_OBJECT(ctx), "stillo-drop")) {
        g_object_set_data_full(G_OBJECT(ctx), "stillo-files", files, free_files);
        return;
    }
    x = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(ctx), "stillo-x"));
    y = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(ctx), "stillo-y"));
    GtkTreePath *hl = NULL;
    g_autoptr(GFile) target = drop_dir_at(tab, view, x, y, &hl);
    if (hl) gtk_tree_path_free(hl);
    set_highlight(view, NULL);
    spring_cancel(tab);
    gboolean ok = target && files;
    if (ok) tab_drop(tab, target, files, tab_drop_action(target, files, ctx) == GDK_ACTION_ASK
                                              ? GDK_ACTION_ASK : gdk_drag_context_get_selected_action(ctx));
    gtk_drag_finish(ctx, ok, FALSE, time);
    g_list_free_full(files, g_object_unref);
}

/* ---- type-ahead ---- */
static gboolean typeahead_reset(gpointer data) {
    Tab *tab = data;
    tab->typeahead_timeout = 0;
    g_clear_pointer(&tab->typeahead, g_free);
    return G_SOURCE_REMOVE;
}

static gboolean typeahead(Tab *tab, GtkWidget *view, GdkEventKey *ev) {
    if (ev->state & (GDK_CONTROL_MASK | GDK_MOD1_MASK | GDK_SUPER_MASK)) return FALSE;
    gunichar c = gdk_keyval_to_unicode(ev->keyval);
    if (!c || !g_unichar_isprint(c) || (c == ' ' && !tab->typeahead)) return FALSE;
    char buf[8] = {0};
    g_unichar_to_utf8(c, buf);
    char *next = g_strconcat(tab->typeahead ? tab->typeahead : "", buf, NULL);
    g_free(tab->typeahead);
    tab->typeahead = next;
    if (tab->typeahead_timeout) g_source_remove(tab->typeahead_timeout);
    tab->typeahead_timeout = g_timeout_add(1000, typeahead_reset, tab);
    g_autofree char *want = g_utf8_casefold(tab->typeahead, -1);
    GtkTreeModel *model = view_model(view);
    GtkTreeIter iter;
    gboolean valid = gtk_tree_model_get_iter_first(model, &iter);
    while (valid) {
        g_autofree char *name = NULL;
        gtk_tree_model_get(model, &iter, COL_NAME, &name, -1);
        g_autofree char *folded = g_utf8_casefold(name ? name : "", -1);
        if (g_str_has_prefix(folded, want)) {
            GtkTreePath *p = gtk_tree_model_get_path(model, &iter);
            select_only(view, p);
            scroll_to(view, p);
            gtk_tree_path_free(p);
            break;
        }
        valid = gtk_tree_model_iter_next(model, &iter);
    }
    return TRUE;
}

static void column_focus(Tab *tab, int index, gboolean select_first);

static gboolean key_press(GtkWidget *view, GdkEventKey *ev, gpointer data) {
    Tab *tab = data;
    tab->active = view;
    Column *col = g_object_get_data(G_OBJECT(view), "column");
    if (col && !(ev->state & (GDK_CONTROL_MASK | GDK_MOD1_MASK))) {
        guint i;
        g_ptr_array_find(tab->cols, col, &i);
        if (ev->keyval == GDK_KEY_Right && i + 1 < tab->cols->len) {
            column_focus(tab, (int)i + 1, TRUE);
            return TRUE;
        }
        if (ev->keyval == GDK_KEY_Left && i > 0) {
            column_focus(tab, (int)i - 1, FALSE);
            return TRUE;
        }
    }
    if (ev->keyval == GDK_KEY_Return || ev->keyval == GDK_KEY_KP_Enter || ev->keyval == GDK_KEY_ISO_Enter) {
        if (ev->state & GDK_MOD1_MASK) return FALSE; /* properties */
        activate_selection(tab, view, (ev->state & GDK_CONTROL_MASK) ? 1 : 0);
        return TRUE;
    }
    if (ev->keyval == GDK_KEY_space && !tab->typeahead && !(ev->state & GDK_CONTROL_MASK)) return FALSE;
    return typeahead(tab, view, ev);
}

/* In the column view only the active column shows a blue selection; the folders leading to it are grey. */
static void mark_columns(Tab *tab) {
    if (!tab->cols) return;
    for (guint i = 0; i < tab->cols->len; i++) {
        Column *c = tab->cols->pdata[i];
        GtkStyleContext *ctx = gtk_widget_get_style_context(c->tree);
        if (c->tree == tab->active) gtk_style_context_remove_class(ctx, "unfocused");
        else gtk_style_context_add_class(ctx, "unfocused");
    }
}

static gboolean focus_in(GtkWidget *view, GdkEvent *ev, gpointer data) {
    (void)ev;
    Tab *tab = data;
    tab->active = view;
    if (is_column_view(view)) mark_columns(tab);
    return FALSE;
}

static gboolean focus_out(GtkWidget *view, GdkEvent *ev, gpointer data) {
    (void)view;
    (void)ev;
    (void)data;
    return FALSE;
}

static void wire(Tab *tab, GtkWidget *view) {
    g_object_set_data(G_OBJECT(view), "tab", tab);
    gtk_style_context_add_class(gtk_widget_get_style_context(view), "files-view");
    gtk_widget_add_events(view, GDK_BUTTON_PRESS_MASK | GDK_BUTTON_RELEASE_MASK | GDK_POINTER_MOTION_MASK |
                                    GDK_BUTTON1_MOTION_MASK | GDK_KEY_PRESS_MASK);
    g_signal_connect(view, "button-press-event", G_CALLBACK(button_press), tab);
    g_signal_connect(view, "button-release-event", G_CALLBACK(button_release), tab);
    g_signal_connect(view, "motion-notify-event", G_CALLBACK(motion), tab);
    g_signal_connect(view, "key-press-event", G_CALLBACK(key_press), tab);
    g_signal_connect(view, "focus-in-event", G_CALLBACK(focus_in), tab);
    g_signal_connect(view, "focus-out-event", G_CALLBACK(focus_out), tab);
    g_signal_connect(view, "drag-data-get", G_CALLBACK(drag_data_get), tab);
    g_signal_connect(view, "drag-end", G_CALLBACK(drag_end), tab);
    gtk_drag_dest_set(view, 0, drag_targets, 1, GDK_ACTION_COPY | GDK_ACTION_MOVE | GDK_ACTION_LINK | GDK_ACTION_ASK);
    g_signal_connect(view, "drag-motion", G_CALLBACK(drag_motion), tab);
    g_signal_connect(view, "drag-leave", G_CALLBACK(drag_leave), tab);
    g_signal_connect(view, "drag-drop", G_CALLBACK(drag_drop), tab);
    g_signal_connect(view, "drag-data-received", G_CALLBACK(drag_data_received), tab);
}

/* ---- list ---- */
static void header_clicked(GtkTreeViewColumn *col, gpointer data) {
    Tab *tab = data;
    FilesWindow *win = tab->win;
    SortKey key = (SortKey)GPOINTER_TO_INT(g_object_get_data(G_OBJECT(col), "sort-key"));
    if (win->sort_key == key) win->sort_desc = !win->sort_desc;
    else {
        win->sort_key = key;
        win->sort_desc = key == SORT_MTIME || key == SORT_SIZE;
    }
    GAction *a = g_action_map_lookup_action(G_ACTION_MAP(win->window), "sort");
    static const char *const names[] = {"name", "size", "modified", "kind"};
    g_action_activate(a, g_variant_new_string(names[key])); /* change_state would skip act_sort */
}

static GtkTreeViewColumn *text_column(Tab *tab, const char *title, GtkTreeCellDataFunc func, int model_col,
                                      SortKey key, int width) {
    GtkCellRenderer *r = gtk_cell_renderer_text_new();
    g_object_set(r, "ellipsize", PANGO_ELLIPSIZE_END, "xpad", 6, NULL);
    GtkTreeViewColumn *col = gtk_tree_view_column_new();
    gtk_tree_view_column_set_title(col, title);
    gtk_tree_view_column_pack_start(col, r, TRUE);
    if (func) gtk_tree_view_column_set_cell_data_func(col, r, func, tab, NULL);
    else gtk_tree_view_column_add_attribute(col, r, "text", model_col);
    gtk_tree_view_column_set_resizable(col, TRUE);
    gtk_tree_view_column_set_sizing(col, GTK_TREE_VIEW_COLUMN_FIXED);
    gtk_tree_view_column_set_fixed_width(col, width);
    g_object_set_data(G_OBJECT(col), "sort-key", GINT_TO_POINTER(key));
    if ((int)key >= 0) {
        gtk_tree_view_column_set_clickable(col, TRUE);
        g_signal_connect(col, "clicked", G_CALLBACK(header_clicked), tab);
    }
    g_object_set(r, "foreground-rgba", NULL, NULL);
    return col;
}

static void build_list(Tab *tab) {
    GtkWidget *tv = gtk_tree_view_new();
    tab->list = tv;
    GtkTreeView *t = GTK_TREE_VIEW(tv);
    gtk_tree_view_set_enable_search(t, FALSE);
    gtk_tree_view_set_rubber_banding(t, TRUE);
    gtk_tree_view_set_fixed_height_mode(t, FALSE);
    gtk_tree_view_set_headers_visible(t, TRUE);
    gtk_tree_selection_set_mode(gtk_tree_view_get_selection(t), GTK_SELECTION_MULTIPLE);
    g_object_set_data(G_OBJECT(tv), "icon-size", GINT_TO_POINTER(tab->win->list_size));

    GtkTreeViewColumn *name = gtk_tree_view_column_new();
    gtk_tree_view_column_set_title(name, "Name");
    GtkCellRenderer *icon = gtk_cell_renderer_pixbuf_new();
    g_object_set(icon, "xpad", 4, "ypad", 2, NULL);
    gtk_tree_view_column_pack_start(name, icon, FALSE);
    gtk_tree_view_column_set_cell_data_func(name, icon, tree_icon_cell, tv, NULL);
    GtkCellRenderer *text = gtk_cell_renderer_text_new();
    g_object_set(text, "ellipsize", PANGO_ELLIPSIZE_MIDDLE, "xpad", 4, NULL);
    gtk_tree_view_column_pack_start(name, text, TRUE);
    gtk_tree_view_column_set_cell_data_func(name, text, name_cell, tab, NULL);
    GtkCellRenderer *star = gtk_cell_renderer_pixbuf_new();
    g_object_set(star, "xpad", 6, "width", 28, NULL);
    gtk_tree_view_column_pack_end(name, star, FALSE);
    gtk_tree_view_column_set_cell_data_func(name, star, star_cell, tab, NULL);
    gtk_tree_view_column_set_expand(name, TRUE);
    gtk_tree_view_column_set_resizable(name, TRUE);
    gtk_tree_view_column_set_sizing(name, GTK_TREE_VIEW_COLUMN_FIXED);
    gtk_tree_view_column_set_fixed_width(name, 320);
    gtk_tree_view_column_set_clickable(name, TRUE);
    g_object_set_data(G_OBJECT(name), "sort-key", GINT_TO_POINTER(SORT_NAME));
    g_signal_connect(name, "clicked", G_CALLBACK(header_clicked), tab);
    gtk_tree_view_append_column(t, name);
    tab->name_column = name;
    tab->where_column = text_column(tab, "Location", NULL, COL_WHERE, (SortKey)-1, 200);
    gtk_tree_view_append_column(t, tab->where_column);
    tab->size_column = text_column(tab, "Size", size_cell, 0, SORT_SIZE, 90);
    GList *cells = gtk_cell_layout_get_cells(GTK_CELL_LAYOUT(tab->size_column));
    g_object_set(cells->data, "xalign", 1.0, NULL);
    g_list_free(cells);
    gtk_tree_view_append_column(t, tab->size_column);
    tab->kind_column = text_column(tab, "Kind", NULL, COL_KIND, SORT_KIND, 150);
    gtk_tree_view_append_column(t, tab->kind_column);
    tab->date_column = text_column(tab, "Date Modified", date_cell, 0, SORT_MTIME, 170);
    gtk_tree_view_append_column(t, tab->date_column);
    g_signal_connect(gtk_tree_view_get_selection(t), "changed", G_CALLBACK(tree_selection_changed), tab);
    g_signal_connect(tv, "row-activated", G_CALLBACK(row_activated), tab);
    wire(tab, tv);
    tab->list_sw = gtk_scrolled_window_new(NULL, NULL);
    gtk_container_add(GTK_CONTAINER(tab->list_sw), tv);
}

/* ---- grid ---- */
static void build_grid(Tab *tab) {
    GtkWidget *iv = gtk_icon_view_new();
    tab->grid = iv;
    GtkIconView *v = GTK_ICON_VIEW(iv);
    gtk_icon_view_set_selection_mode(v, GTK_SELECTION_MULTIPLE);
    gtk_icon_view_set_item_orientation(v, GTK_ORIENTATION_VERTICAL);
    gtk_icon_view_set_column_spacing(v, 6);
    gtk_icon_view_set_row_spacing(v, 8);
    gtk_icon_view_set_item_padding(v, 6);
    gtk_icon_view_set_margin(v, 12);
    gtk_icon_view_set_activate_on_single_click(v, FALSE);
    GtkCellRenderer *icon = gtk_cell_renderer_pixbuf_new();
    g_object_set(icon, "xalign", 0.5, "yalign", 1.0, NULL);
    gtk_cell_layout_pack_start(GTK_CELL_LAYOUT(iv), icon, FALSE);
    gtk_cell_layout_set_cell_data_func(GTK_CELL_LAYOUT(iv), icon, icon_cell, iv, NULL);
    GtkCellRenderer *text = gtk_cell_renderer_text_new();
    g_object_set(text, "xalign", 0.5, "alignment", PANGO_ALIGN_CENTER, "wrap-mode", PANGO_WRAP_WORD_CHAR, "yalign",
                 0.0, NULL);
    gtk_cell_layout_pack_start(GTK_CELL_LAYOUT(iv), text, FALSE);
    gtk_cell_layout_set_cell_data_func(GTK_CELL_LAYOUT(iv), text, grid_text_cell, tab, NULL);
    g_signal_connect(iv, "selection-changed", G_CALLBACK(selection_changed), tab);
    g_signal_connect(iv, "item-activated", G_CALLBACK(item_activated), tab);
    wire(tab, iv);
    tab->grid_sw = gtk_scrolled_window_new(NULL, NULL);
    gtk_container_add(GTK_CONTAINER(tab->grid_sw), iv);
    view_set_grid_size(tab, tab->win->grid_size);
}

void view_set_grid_size(Tab *tab, int size) {
    if (!tab->grid) return;
    GList *cells = gtk_cell_layout_get_cells(GTK_CELL_LAYOUT(tab->grid));
    GtkCellRenderer *icon = cells->data, *text = cells->next->data;
    g_list_free(cells);
    gtk_cell_renderer_set_fixed_size(icon, size + 8, size + 6);
    g_object_set(text, "wrap-width", size + 40, NULL);
    gtk_icon_view_set_item_width(GTK_ICON_VIEW(tab->grid), size + 44);
    g_object_set_data(G_OBJECT(tab->grid), "icon-size", GINT_TO_POINTER(size));
    gtk_widget_queue_resize(tab->grid);
}

/* ---- columns ---- */
static void column_free(gpointer p) {
    Column *c = p;
    if (c->sw) gtk_widget_destroy(c->sw);
    dir_free(c->dir);
    g_free(c);
}

static void restore_chain(Tab *tab);

static void column_loaded(Dir *dir, const GError *error, gpointer data) {
    (void)dir;
    (void)error;
    Column *c = data;
    Tab *tab = c->tab;
    restore_chain(tab);
    if (tab->pending_select && tab->mode == VIEW_COLUMNS && c == g_ptr_array_index(tab->cols, tab->cols->len - 1))
        view_select_files(tab, tab->pending_select);
    tab_update_status(tab);
}

static void truncate_columns(Tab *tab, guint keep) {
    if (tab->col_preview) gtk_widget_hide(tab->col_preview);
    while (tab->cols->len > keep) g_ptr_array_remove_index(tab->cols, tab->cols->len - 1);
}

static void column_selection_changed(GtkTreeSelection *sel, gpointer data);

static Column *add_column(Tab *tab, GFile *location) {
    Column *c = g_new0(Column, 1);
    c->tab = tab;
    c->dir = dir_new(location, tab->win->show_hidden);
    dir_set_sort(c->dir, tab->win->sort_key, tab->win->sort_desc);
    GtkWidget *tv = gtk_tree_view_new_with_model(GTK_TREE_MODEL(dir_store(c->dir)));
    c->tree = tv;
    GtkTreeView *t = GTK_TREE_VIEW(tv);
    gtk_tree_view_set_headers_visible(t, FALSE);
    gtk_tree_view_set_enable_search(t, FALSE);
    gtk_tree_selection_set_mode(gtk_tree_view_get_selection(t), GTK_SELECTION_MULTIPLE);
    g_object_set_data(G_OBJECT(tv), "icon-size", GINT_TO_POINTER(18));
    g_object_set_data(G_OBJECT(tv), "column", c);
    GtkTreeViewColumn *col = gtk_tree_view_column_new();
    GtkCellRenderer *icon = gtk_cell_renderer_pixbuf_new();
    g_object_set(icon, "xpad", 4, "ypad", 3, NULL);
    gtk_tree_view_column_pack_start(col, icon, FALSE);
    gtk_tree_view_column_set_cell_data_func(col, icon, tree_icon_cell, tv, NULL);
    GtkCellRenderer *text = gtk_cell_renderer_text_new();
    g_object_set(text, "ellipsize", PANGO_ELLIPSIZE_MIDDLE, "xpad", 2, NULL);
    gtk_tree_view_column_pack_start(col, text, TRUE);
    gtk_tree_view_column_set_cell_data_func(col, text, name_cell, tab, NULL);
    GtkCellRenderer *chev = gtk_cell_renderer_pixbuf_new();
    g_object_set(chev, "xpad", 6, NULL);
    gtk_tree_view_column_pack_end(col, chev, FALSE);
    gtk_tree_view_column_set_cell_data_func(col, chev, chevron_cell, tab, NULL);
    gtk_tree_view_append_column(t, col);
    g_signal_connect(gtk_tree_view_get_selection(t), "changed", G_CALLBACK(column_selection_changed), c);
    g_signal_connect(tv, "row-activated", G_CALLBACK(row_activated), tab);
    wire(tab, tv);
    c->sw = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(c->sw), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_size_request(c->sw, 220, -1);
    gtk_container_add(GTK_CONTAINER(c->sw), tv);
    gtk_box_pack_start(GTK_BOX(tab->columns_box), c->sw, FALSE, FALSE, 0);
    if (tab->col_preview) gtk_box_reorder_child(GTK_BOX(tab->columns_box), tab->col_preview, -1);
    gtk_widget_show_all(c->sw);
    g_ptr_array_add(tab->cols, c);
    dir_load(c->dir, column_loaded, c);
    return c;
}

static gboolean scroll_columns_end(gpointer data) {
    Tab *tab = data;
    GtkAdjustment *adj = gtk_scrolled_window_get_hadjustment(GTK_SCROLLED_WINDOW(tab->columns_sw));
    gtk_adjustment_set_value(adj, gtk_adjustment_get_upper(adj) - gtk_adjustment_get_page_size(adj));
    return G_SOURCE_REMOVE;
}

static void column_selection_changed(GtkTreeSelection *sel, gpointer data) {
    Column *c = data;
    Tab *tab = c->tab;
    guint index;
    if (!g_ptr_array_find(tab->cols, c, &index)) return;
    GtkTreeModel *model;
    GList *rows = gtk_tree_selection_get_selected_rows(sel, &model);
    if (g_list_length(rows) == 1) {
        GtkTreeIter iter;
        gtk_tree_model_get_iter(model, &iter, rows->data);
        GFile *file = NULL;
        GFileInfo *info = NULL;
        gboolean dir = FALSE;
        gtk_tree_model_get(model, &iter, COL_FILE, &file, COL_INFO, &info, COL_IS_DIR, &dir, -1);
        gboolean same = index + 1 < tab->cols->len &&
                        g_file_equal(dir_location(((Column *)tab->cols->pdata[index + 1])->dir), file);
        if (!same) {
            truncate_columns(tab, index + 1);
            if (dir) {
                add_column(tab, file);
                g_set_object(&tab->location, file);
            } else {
                g_set_object(&tab->location, dir_location(c->dir));
                preview_pane_show(tab->col_preview, file, info);
                gtk_widget_show(tab->col_preview);
            }
            g_idle_add(scroll_columns_end, tab);
        }
        g_clear_object(&file);
        g_clear_object(&info);
    } else if (rows) {
        truncate_columns(tab, index + 1);
        g_set_object(&tab->location, dir_location(c->dir));
    }
    g_list_free_full(rows, (GDestroyNotify)gtk_tree_path_free);
    tab->active = c->tree;
    mark_columns(tab);
    tab_selection_changed(tab);
}

static void column_focus(Tab *tab, int index, gboolean select_first) {
    Column *c = tab->cols->pdata[index];
    tab->active = c->tree;
    mark_columns(tab);
    gtk_widget_grab_focus(c->tree);
    GtkTreeSelection *sel = gtk_tree_view_get_selection(GTK_TREE_VIEW(c->tree));
    if (select_first && gtk_tree_selection_count_selected_rows(sel) == 0) {
        GtkTreePath *p = gtk_tree_path_new_first();
        gtk_tree_view_set_cursor(GTK_TREE_VIEW(c->tree), p, NULL, FALSE);
        gtk_tree_path_free(p);
    } else if (!select_first) {
        /* Going back left: the folder stays selected there; close what was to its right. */
        g_set_object(&tab->location, dir_location(c->dir));
        GList *rows = gtk_tree_selection_get_selected_rows(sel, NULL);
        if (rows) gtk_tree_view_set_cursor(GTK_TREE_VIEW(c->tree), rows->data, NULL, FALSE);
        g_list_free_full(rows, (GDestroyNotify)gtk_tree_path_free);
    }
}

void view_columns_reset(Tab *tab) {
    truncate_columns(tab, 0);
    if (!tab->location || tab->virtual_kind) return;
    /* The chain of folders from home (or the mount, or /) down to the location, as Finder shows it. */
    GList *chain = NULL;
    g_autoptr(GFile) home = g_file_new_for_path(g_get_home_dir());
    g_autoptr(GMount) mount = g_file_find_enclosing_mount(tab->location, NULL, NULL);
    g_autoptr(GFile) mroot = mount ? g_mount_get_root(mount) : NULL;
    GFile *f = g_object_ref(tab->location);
    while (f) {
        chain = g_list_prepend(chain, f);
        if (g_file_equal(f, home) || (mroot && g_file_equal(f, mroot)) || g_list_length(chain) >= 8) break;
        f = g_file_get_parent(f);
    }
    for (GList *l = chain; l; l = l->next) {
        Column *c = add_column(tab, l->data);
        if (l->next) {
            /* Select the next folder in this column once it shows up. */
            g_object_set_data_full(G_OBJECT(c->tree), "want", g_object_ref(l->next->data), g_object_unref);
        }
    }
    g_list_free_full(chain, g_object_unref);
    tab->active = ((Column *)tab->cols->pdata[tab->cols->len - 1])->tree;
    mark_columns(tab);
    g_idle_add(scroll_columns_end, tab);
}

static void column_row_inserted(GtkTreeModel *model, GtkTreePath *path, GtkTreeIter *iter, gpointer data) {
    (void)path;
    GtkWidget *tv = data;
    GFile *want = g_object_get_data(G_OBJECT(tv), "want");
    if (!want) return;
    GFile *file = NULL;
    gtk_tree_model_get(model, iter, COL_FILE, &file, -1);
    (void)file;
    g_clear_object(&file);
}

/* The column chain is restored by selecting the wanted folder in each column when its folder finished loading. */
static void restore_chain(Tab *tab) {
    for (guint i = 0; i + 1 < tab->cols->len; i++) {
        Column *c = tab->cols->pdata[i];
        GFile *want = g_object_get_data(G_OBJECT(c->tree), "want");
        GtkTreeIter iter;
        if (!want || !dir_find(c->dir, want, &iter)) continue;
        GtkTreeSelection *sel = gtk_tree_view_get_selection(GTK_TREE_VIEW(c->tree));
        g_signal_handlers_block_by_func(sel, column_selection_changed, c);
        GtkTreePath *p = gtk_tree_model_get_path(GTK_TREE_MODEL(dir_store(c->dir)), &iter);
        gtk_tree_selection_unselect_all(sel);
        gtk_tree_selection_select_path(sel, p);
        gtk_tree_view_scroll_to_cell(GTK_TREE_VIEW(c->tree), p, NULL, TRUE, 0.3, 0);
        gtk_tree_path_free(p);
        g_signal_handlers_unblock_by_func(sel, column_selection_changed, c);
        g_object_set_data(G_OBJECT(c->tree), "want", NULL);
    }
}

static void build_columns(Tab *tab) {
    tab->cols = g_ptr_array_new_with_free_func(column_free);
    tab->columns_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(tab->columns_box), "column-view");
    tab->col_preview = preview_pane_new();
    gtk_widget_set_no_show_all(tab->col_preview, TRUE);
    gtk_box_pack_end(GTK_BOX(tab->columns_box), tab->col_preview, TRUE, TRUE, 0);
    tab->columns_sw = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(tab->columns_sw), GTK_POLICY_AUTOMATIC, GTK_POLICY_NEVER);
    gtk_container_add(GTK_CONTAINER(tab->columns_sw), tab->columns_box);
    (void)column_row_inserted;
}

void view_build(Tab *tab) {
    tab->stack = gtk_stack_new();
    gtk_stack_set_transition_type(GTK_STACK(tab->stack), GTK_STACK_TRANSITION_TYPE_CROSSFADE);
    gtk_stack_set_transition_duration(GTK_STACK(tab->stack), 120);
    build_grid(tab);
    build_list(tab);
    build_columns(tab);
    gtk_stack_add_named(GTK_STACK(tab->stack), tab->grid_sw, "grid");
    gtk_stack_add_named(GTK_STACK(tab->stack), tab->list_sw, "list");
    gtk_stack_add_named(GTK_STACK(tab->stack), tab->columns_sw, "columns");
}

void view_attach(Tab *tab) {
    Dir *shown = tab_shown(tab);
    GtkTreeModel *model = shown ? GTK_TREE_MODEL(dir_store(shown)) : NULL;
    gboolean virtual_list = tab->virtual_kind || tab->query;
    gtk_tree_view_column_set_visible(tab->where_column, virtual_list);
    if (tab->mode == VIEW_LIST && gtk_tree_view_get_model(GTK_TREE_VIEW(tab->list)) != model)
        gtk_tree_view_set_model(GTK_TREE_VIEW(tab->list), model);
    if (tab->mode == VIEW_GRID && gtk_icon_view_get_model(GTK_ICON_VIEW(tab->grid)) != model)
        gtk_icon_view_set_model(GTK_ICON_VIEW(tab->grid), model);
    /* Only the visible view holds the store, so a big folder fills one view. */
    if (tab->mode != VIEW_LIST) gtk_tree_view_set_model(GTK_TREE_VIEW(tab->list), NULL);
    if (tab->mode != VIEW_GRID) gtk_icon_view_set_model(GTK_ICON_VIEW(tab->grid), NULL);
    if (tab->mode == VIEW_COLUMNS) restore_chain(tab);
    tab->active = tab->mode == VIEW_LIST ? tab->list : tab->mode == VIEW_GRID ? tab->grid
                : tab->cols->len ? ((Column *)tab->cols->pdata[tab->cols->len - 1])->tree : NULL;
}

void view_set_mode(Tab *tab, ViewMode mode) {
    /* Columns cannot show search results, Recent or Starred: those stay a list. */
    if (mode == VIEW_COLUMNS && (tab->virtual_kind || tab->query)) mode = VIEW_LIST;
    ViewMode old = tab->mode;
    /* The selection survives the switch (in columns the last column may still be loading). */
    GList *keep = old != mode && tab->active ? tab_selection(tab, NULL) : NULL;
    tab->mode = mode;
    if (mode == VIEW_COLUMNS && (old != VIEW_COLUMNS || tab->cols->len == 0)) view_columns_reset(tab);
    if (mode != VIEW_COLUMNS) truncate_columns(tab, 0);
    gtk_stack_set_visible_child_name(GTK_STACK(tab->stack),
                                     mode == VIEW_GRID ? "grid" : mode == VIEW_LIST ? "list" : "columns");
    view_attach(tab);
    if (keep) {
        g_list_free_full(tab->pending_select, g_object_unref);
        tab->pending_select = keep;
        view_select_files(tab, keep);
    }
}

void view_select_files(Tab *tab, GList *files) {
    GtkWidget *view = tab->active;
    Dir *dir = tab_shown(tab);
    if (!view || !dir || !files) return;
    unselect_all(view);
    gboolean first = TRUE, all = TRUE;
    for (GList *l = files; l; l = l->next) {
        GtkTreeIter iter;
        if (!dir_find(dir, l->data, &iter)) {
            all = FALSE;
            continue;
        }
        GtkTreePath *p = gtk_tree_model_get_path(view_model(view), &iter);
        if (!p) continue;
        select_path(view, p, TRUE);
        if (first) {
            set_cursor(view, p);
            if (IS_TREE(view)) gtk_tree_view_scroll_to_cell(GTK_TREE_VIEW(view), p, NULL, TRUE, 0.4, 0);
            else gtk_icon_view_scroll_to_path(GTK_ICON_VIEW(view), p, TRUE, 0.4, 0);
        }
        first = FALSE;
        gtk_tree_path_free(p);
    }
    if (all || !dir_loading(dir)) {
        g_list_free_full(tab->pending_select, g_object_unref);
        tab->pending_select = NULL;
    }
}

void view_unselect(Tab *tab) {
    if (tab->active) unselect_all(tab->active);
}

void view_select_all(Tab *tab, gboolean invert) {
    GtkWidget *view = tab->active;
    if (!view) return;
    if (!invert) {
        if (IS_TREE(view)) gtk_tree_selection_select_all(gtk_tree_view_get_selection(GTK_TREE_VIEW(view)));
        else gtk_icon_view_select_all(GTK_ICON_VIEW(view));
        return;
    }
    GtkTreeModel *model = view_model(view);
    int n = model ? gtk_tree_model_iter_n_children(model, NULL) : 0;
    for (int i = 0; i < n; i++) {
        GtkTreePath *p = gtk_tree_path_new_from_indices(i, -1);
        select_path(view, p, !is_selected(view, p));
        gtk_tree_path_free(p);
    }
}

void view_refresh_file(Tab *tab, GFile *file) {
    Dir *dirs[16];
    int n = 0;
    if (tab->dir) dirs[n++] = tab->dir;
    if (tab->search_dir) dirs[n++] = tab->search_dir;
    for (guint i = 0; tab->cols && i < tab->cols->len && n < 16; i++) dirs[n++] = ((Column *)tab->cols->pdata[i])->dir;
    for (int i = 0; i < n; i++) {
        GtkTreeIter iter;
        if (!dir_find(dirs[i], file, &iter)) continue;
        GtkTreeModel *m = GTK_TREE_MODEL(dir_store(dirs[i]));
        GtkTreePath *p = gtk_tree_model_get_path(m, &iter);
        gtk_tree_model_row_changed(m, p, &iter);
        gtk_tree_path_free(p);
    }
}
