// One folder as a sorted GtkListStore, filled asynchronously and kept current with a GFileMonitor. Virtual lists
// (Recent, Starred, search results) use the same store without a folder behind them.
#include "files.h"
#include <string.h>

struct Dir {
    GFile *location;
    char *virtual_kind;
    GtkListStore *store;
    GHashTable *rows; /* uri -> GtkTreeIter* (list store iters persist) */
    GCancellable *cancel;
    GFileMonitor *monitor;
    gboolean show_hidden, loading;
    SortKey sort_key;
    gboolean descending;
    DirDoneFn done;
    gpointer done_data;
    GHashTable *cut;  /* uris dimmed because they were cut */
    int pending;      /* outstanding info queries of a virtual load */
};

static const char *attributes =
    "standard::*,time::modified,time::created,time::access,unix::mode,unix::uid,unix::gid,unix::nlink,"
    "access::*,thumbnail::*,trash::*,owner::*,mountable::*,filesystem::readonly,recent::modified,id::filesystem";

const char *dir_query_attributes(void) { return attributes; }

char *format_size(gint64 size) {
    if (size < 0) return g_strdup("");
    return g_format_size((guint64)size);
}

char *format_date(gint64 seconds) {
    if (seconds <= 0) return g_strdup("");
    g_autoptr(GDateTime) t = g_date_time_new_from_unix_local(seconds);
    g_autoptr(GDateTime) now = g_date_time_new_now_local();
    if (!t) return g_strdup("");
    int days = g_date_time_get_day_of_year(now) - g_date_time_get_day_of_year(t);
    gboolean same_year = g_date_time_get_year(now) == g_date_time_get_year(t);
    if (same_year && days == 0) return g_date_time_format(t, "Today, %H:%M");
    if (same_year && days == 1) return g_date_time_format(t, "Yesterday, %H:%M");
    if (same_year) return g_date_time_format(t, "%e %b, %H:%M");
    return g_date_time_format(t, "%e %b %Y");
}

char *file_kind(GFileInfo *info) {
    if (!info) return g_strdup("");
    if (g_file_info_get_file_type(info) == G_FILE_TYPE_DIRECTORY) return g_strdup("Folder");
    if (g_file_info_get_file_type(info) == G_FILE_TYPE_MOUNTABLE) return g_strdup("Location");
    const char *type = g_file_info_get_attribute_string(info, G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE);
    if (!type) type = g_file_info_get_attribute_string(info, G_FILE_ATTRIBUTE_STANDARD_FAST_CONTENT_TYPE);
    if (!type) return g_strdup("File");
    char *desc = g_content_type_get_description(type);
    if (desc && *desc) desc[0] = g_unichar_toupper(desc[0]) < 128 ? (char)g_ascii_toupper(desc[0]) : desc[0];
    return desc ? desc : g_strdup("File");
}

static gboolean is_dir_info(GFileInfo *info) {
    GFileType t = g_file_info_get_file_type(info);
    return t == G_FILE_TYPE_DIRECTORY || t == G_FILE_TYPE_MOUNTABLE ||
           (t == G_FILE_TYPE_SHORTCUT && g_file_info_has_attribute(info, G_FILE_ATTRIBUTE_STANDARD_TARGET_URI) &&
            g_str_has_suffix(g_file_info_get_attribute_string(info, G_FILE_ATTRIBUTE_STANDARD_TARGET_URI), "/"));
}

static int compare(GtkTreeModel *model, GtkTreeIter *a, GtkTreeIter *b, gpointer data) {
    Dir *dir = data;
    gboolean da, db;
    gtk_tree_model_get(model, a, COL_IS_DIR, &da, -1);
    gtk_tree_model_get(model, b, COL_IS_DIR, &db, -1);
    if (da != db) return da ? -1 : 1; /* folders first, whichever way the list runs */
    int r = 0;
    if (dir->sort_key == SORT_SIZE) {
        gint64 x, y;
        gtk_tree_model_get(model, a, COL_SIZE, &x, -1);
        gtk_tree_model_get(model, b, COL_SIZE, &y, -1);
        r = x < y ? -1 : x > y;
    } else if (dir->sort_key == SORT_MTIME) {
        gint64 x, y;
        gtk_tree_model_get(model, a, COL_MTIME, &x, -1);
        gtk_tree_model_get(model, b, COL_MTIME, &y, -1);
        r = x < y ? -1 : x > y;
    } else if (dir->sort_key == SORT_KIND) {
        g_autofree char *x = NULL, *y = NULL;
        gtk_tree_model_get(model, a, COL_KIND, &x, -1);
        gtk_tree_model_get(model, b, COL_KIND, &y, -1);
        r = g_strcmp0(x, y);
    }
    if (r == 0) {
        g_autofree char *x = NULL, *y = NULL;
        gtk_tree_model_get(model, a, COL_SORT, &x, -1);
        gtk_tree_model_get(model, b, COL_SORT, &y, -1);
        r = g_strcmp0(x, y);
    }
    return dir->descending ? -r : r;
}

static GList *all_dirs; /* every live Dir, for dir_files_changed */

static Dir *dir_alloc(void) {
    Dir *dir = g_new0(Dir, 1);
    dir->store = gtk_list_store_new(N_COLS, G_TYPE_FILE, G_TYPE_FILE_INFO, G_TYPE_STRING, G_TYPE_ICON, G_TYPE_INT64,
                                    G_TYPE_INT64, G_TYPE_BOOLEAN, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING,
                                    G_TYPE_BOOLEAN);
    dir->rows = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)gtk_tree_iter_free);
    dir->cut = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    gtk_tree_sortable_set_sort_func(GTK_TREE_SORTABLE(dir->store), 0, compare, dir, NULL);
    gtk_tree_sortable_set_sort_column_id(GTK_TREE_SORTABLE(dir->store), 0, GTK_SORT_ASCENDING);
    all_dirs = g_list_prepend(all_dirs, dir);
    return dir;
}

Dir *dir_new(GFile *location, gboolean show_hidden) {
    Dir *dir = dir_alloc();
    dir->location = g_object_ref(location);
    dir->show_hidden = show_hidden;
    return dir;
}

Dir *dir_new_virtual(const char *kind) {
    Dir *dir = dir_alloc();
    dir->virtual_kind = g_strdup(kind);
    return dir;
}

GtkListStore *dir_store(Dir *dir) { return dir->store; }
GFile *dir_location(Dir *dir) { return dir->location; }
const char *dir_virtual(Dir *dir) { return dir->virtual_kind; }
gboolean dir_loading(Dir *dir) { return dir->loading; }

void dir_set_sort(Dir *dir, SortKey key, gboolean descending) {
    dir->sort_key = key;
    dir->descending = descending;
    gtk_tree_sortable_set_sort_func(GTK_TREE_SORTABLE(dir->store), 0, compare, dir, NULL); /* resorts */
}

static void fill_row(Dir *dir, GtkTreeIter *iter, GFile *file, GFileInfo *info) {
    const char *name = g_file_info_get_display_name(info);
    if (!name) name = g_file_info_get_name(info);
    if (!name) name = "";
    gboolean is_dir = is_dir_info(info);
    gint64 size = is_dir ? -1 : g_file_info_get_size(info);
    gint64 mtime = 0;
    if (g_file_info_has_attribute(info, G_FILE_ATTRIBUTE_TIME_MODIFIED))
        mtime = (gint64)g_file_info_get_attribute_uint64(info, G_FILE_ATTRIBUTE_TIME_MODIFIED);
    if (dir->virtual_kind && g_str_equal(dir->virtual_kind, "recent") &&
        g_file_info_has_attribute(info, "recent::modified"))
        mtime = g_file_info_get_attribute_int64(info, "recent::modified");
    g_autofree char *key = g_utf8_collate_key_for_filename(name, -1);
    g_autofree char *kind = file_kind(info);
    g_autofree char *where = NULL;
    if (dir->virtual_kind || (dir->location && g_file_has_uri_scheme(dir->location, "trash"))) {
        const char *orig = g_file_info_get_attribute_byte_string(info, G_FILE_ATTRIBUTE_TRASH_ORIG_PATH);
        g_autoptr(GFile) parent = orig ? NULL : g_file_get_parent(file);
        if (orig) where = g_path_get_dirname(orig);
        else if (parent) where = g_file_get_parse_name(parent);
        const char *home = g_get_home_dir();
        if (where && g_str_has_prefix(where, home)) {
            char *short_where = g_strconcat("~", where + strlen(home), NULL);
            g_free(where);
            where = short_where;
        }
    }
    gboolean dim = g_file_info_get_attribute_boolean(info, G_FILE_ATTRIBUTE_STANDARD_IS_HIDDEN) || g_file_info_get_attribute_boolean(info, G_FILE_ATTRIBUTE_STANDARD_IS_BACKUP);
    g_autofree char *uri = g_file_get_uri(file);
    if (g_hash_table_contains(dir->cut, uri)) dim = TRUE;
    GIcon *icon = g_file_info_get_icon(info);
    gtk_list_store_set(dir->store, iter, COL_FILE, file, COL_INFO, info, COL_NAME, name, COL_GICON, icon,
                       COL_SIZE, size, COL_MTIME, mtime, COL_IS_DIR, is_dir, COL_SORT, key, COL_KIND, kind,
                       COL_WHERE, where, COL_DIM, dim, -1);
}

void dir_add_info(Dir *dir, GFile *file, GFileInfo *info) {
    if (!dir->show_hidden && !dir->virtual_kind &&
        (g_file_info_get_attribute_boolean(info, G_FILE_ATTRIBUTE_STANDARD_IS_HIDDEN) || g_file_info_get_attribute_boolean(info, G_FILE_ATTRIBUTE_STANDARD_IS_BACKUP)))
        return;
    g_autofree char *uri = g_file_get_uri(file);
    GtkTreeIter *existing = g_hash_table_lookup(dir->rows, uri);
    if (existing) {
        fill_row(dir, existing, file, info);
        return;
    }
    GtkTreeIter iter;
    gtk_list_store_insert(dir->store, &iter, -1);
    fill_row(dir, &iter, file, info);
    g_hash_table_insert(dir->rows, g_steal_pointer(&uri), gtk_tree_iter_copy(&iter));
}

gboolean dir_find(Dir *dir, GFile *file, GtkTreeIter *iter) {
    g_autofree char *uri = g_file_get_uri(file);
    GtkTreeIter *found = g_hash_table_lookup(dir->rows, uri);
    if (found && iter) *iter = *found;
    return found != NULL;
}

static void remove_file(Dir *dir, GFile *file) {
    g_autofree char *uri = g_file_get_uri(file);
    GtkTreeIter *found = g_hash_table_lookup(dir->rows, uri);
    if (!found) return;
    gtk_list_store_remove(dir->store, found);
    g_hash_table_remove(dir->rows, uri);
}

void dir_clear(Dir *dir) {
    gtk_list_store_clear(dir->store);
    g_hash_table_remove_all(dir->rows);
}

static void finish(Dir *dir, const GError *error) {
    dir->loading = FALSE;
    if (dir->done) dir->done(dir, error, dir->done_data);
}

/* ---- real folders ---- */
typedef struct {
    Dir *dir;
    GFile *file;
} Query;

static void queried(GObject *source, GAsyncResult *res, gpointer data) {
    Query *q = data;
    g_autoptr(GError) error = NULL;
    g_autoptr(GFileInfo) info = g_file_query_info_finish(G_FILE(source), res, &error);
    if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
        Dir *dir = q->dir;
        if (info) dir_add_info(dir, q->file, info);
        else if (!dir->virtual_kind && g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND)) remove_file(dir, q->file);
        if (dir->virtual_kind && dir->pending > 0 && --dir->pending == 0) finish(dir, NULL);
    }
    g_object_unref(q->file);
    g_free(q);
}

static void query_file(Dir *dir, GFile *file) {
    Query *q = g_new0(Query, 1);
    q->dir = dir;
    q->file = g_object_ref(file);
    g_file_query_info_async(file, attributes, G_FILE_QUERY_INFO_NONE, G_PRIORITY_DEFAULT, dir->cancel, queried, q);
}

/* Files our own operations created, changed or removed. Network folders (sftp, smb) send no change events, so the
 * folders listing them would go stale: look each file up again in every open folder that holds it. On local disks
 * this repeats what the monitor already did, which is harmless. */
void dir_files_changed(GList *files) {
    for (GList *f = files; f; f = f->next) {
        g_autoptr(GFile) parent = g_file_get_parent(f->data);
        for (GList *d = all_dirs; d; d = d->next) {
            Dir *dir = d->data;
            if (dir->virtual_kind) {
                if (dir_find(dir, f->data, NULL)) query_file(dir, f->data);
            } else if (parent && dir->location && g_file_equal(dir->location, parent) && !dir->loading) {
                query_file(dir, f->data);
            }
        }
    }
}

void dir_refresh_row(Dir *dir, GFile *file) {
    if (dir_find(dir, file, NULL)) query_file(dir, file);
}

void dir_set_cut(Dir *dir, GList *files) {
    g_hash_table_remove_all(dir->cut);
    for (GList *l = files; l; l = l->next) g_hash_table_add(dir->cut, g_file_get_uri(l->data));
    GHashTableIter it;
    gpointer key, value;
    g_hash_table_iter_init(&it, dir->rows);
    while (g_hash_table_iter_next(&it, &key, &value)) {
        GFileInfo *info = NULL;
        gtk_tree_model_get(GTK_TREE_MODEL(dir->store), value, COL_INFO, &info, -1);
        gboolean dim = g_hash_table_contains(dir->cut, key) ||
                       (info && (g_file_info_get_attribute_boolean(info, G_FILE_ATTRIBUTE_STANDARD_IS_HIDDEN) || g_file_info_get_attribute_boolean(info, G_FILE_ATTRIBUTE_STANDARD_IS_BACKUP)));
        gtk_list_store_set(dir->store, value, COL_DIM, dim, -1);
        g_clear_object(&info);
    }
}

static void changed(GFileMonitor *monitor, GFile *file, GFile *other, GFileMonitorEvent event, gpointer data) {
    (void)monitor;
    Dir *dir = data;
    switch (event) {
    case G_FILE_MONITOR_EVENT_CREATED:
    case G_FILE_MONITOR_EVENT_MOVED_IN:
    case G_FILE_MONITOR_EVENT_CHANGES_DONE_HINT:
    case G_FILE_MONITOR_EVENT_ATTRIBUTE_CHANGED:
        query_file(dir, file);
        break;
    case G_FILE_MONITOR_EVENT_CHANGED:
        if (dir_find(dir, file, NULL)) query_file(dir, file);
        break;
    case G_FILE_MONITOR_EVENT_DELETED:
    case G_FILE_MONITOR_EVENT_MOVED_OUT:
    case G_FILE_MONITOR_EVENT_UNMOUNTED:
        remove_file(dir, file);
        break;
    case G_FILE_MONITOR_EVENT_RENAMED:
        remove_file(dir, file);
        if (other) query_file(dir, other);
        break;
    default:
        break;
    }
}

static void next_files(GObject *source, GAsyncResult *res, gpointer data);

static void enumerated(GObject *source, GAsyncResult *res, gpointer data) {
    Dir *dir = data;
    g_autoptr(GError) error = NULL;
    GFileEnumerator *en = g_file_enumerate_children_finish(G_FILE(source), res, &error);
    if (!en) {
        if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) finish(dir, error);
        return;
    }
    g_file_enumerator_next_files_async(en, 256, G_PRIORITY_DEFAULT, dir->cancel, next_files, dir);
}

static void next_files(GObject *source, GAsyncResult *res, gpointer data) {
    GFileEnumerator *en = G_FILE_ENUMERATOR(source);
    g_autoptr(GError) error = NULL;
    GList *infos = g_file_enumerator_next_files_finish(en, res, &error);
    if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
        g_object_unref(en);
        return;
    }
    Dir *dir = data;
    for (GList *l = infos; l; l = l->next) {
        g_autoptr(GFile) child = g_file_enumerator_get_child(en, l->data);
        dir_add_info(dir, child, l->data);
    }
    gboolean more = infos != NULL;
    g_list_free_full(infos, g_object_unref);
    if (more && !error) {
        g_file_enumerator_next_files_async(en, 256, G_PRIORITY_DEFAULT, dir->cancel, next_files, dir);
        return;
    }
    g_file_enumerator_close_async(en, G_PRIORITY_DEFAULT, NULL, NULL, NULL);
    g_object_unref(en);
    finish(dir, error);
}

/* ---- virtual lists ---- */
static void load_recent(Dir *dir) {
    GList *items = gtk_recent_manager_get_items(gtk_recent_manager_get_default());
    int count = 0;
    for (GList *l = items; l; l = l->next) {
        GtkRecentInfo *ri = l->data;
        if (count >= 300 || !gtk_recent_info_exists(ri)) continue;
        const char *uri = gtk_recent_info_get_uri(ri);
        if (!g_str_has_prefix(uri, "file://")) continue;
        g_autoptr(GFile) file = g_file_new_for_uri(uri);
        GFileInfo *info = g_file_query_info(file, attributes, G_FILE_QUERY_INFO_NONE, NULL, NULL);
        if (!info) continue;
        g_file_info_set_attribute_int64(info, "recent::modified", (gint64)gtk_recent_info_get_modified(ri));
        dir_add_info(dir, file, info);
        g_object_unref(info);
        count++;
    }
    g_list_free_full(items, (GDestroyNotify)gtk_recent_info_unref);
    finish(dir, NULL);
}

static void load_starred(Dir *dir) {
    GList *files = starred_list();
    for (GList *l = files; l; l = l->next) {
        dir->pending++;
        query_file(dir, l->data);
    }
    g_list_free_full(files, g_object_unref);
    if (dir->pending == 0) finish(dir, NULL);
}

static gboolean finish_idle(gpointer data) {
    finish(data, NULL);
    return G_SOURCE_REMOVE;
}

void dir_load(Dir *dir, DirDoneFn done, gpointer data) {
    if (dir->cancel) g_cancellable_cancel(dir->cancel);
    g_clear_object(&dir->cancel);
    g_clear_object(&dir->monitor);
    dir->cancel = g_cancellable_new();
    dir->done = done;
    dir->done_data = data;
    dir->loading = TRUE;
    dir->pending = 0;
    dir_clear(dir);
    if (dir->virtual_kind) {
        if (g_str_equal(dir->virtual_kind, "recent")) load_recent(dir);
        else if (g_str_equal(dir->virtual_kind, "starred")) load_starred(dir);
        else g_idle_add(finish_idle, dir); /* search: rows come from search.c */
        return;
    }
    dir->monitor = g_file_monitor_directory(dir->location, G_FILE_MONITOR_WATCH_MOVES, NULL, NULL);
    if (dir->monitor) {
        g_file_monitor_set_rate_limit(dir->monitor, 400);
        g_signal_connect(dir->monitor, "changed", G_CALLBACK(changed), dir);
    }
    g_file_enumerate_children_async(dir->location, attributes, G_FILE_QUERY_INFO_NONE, G_PRIORITY_DEFAULT,
                                    dir->cancel, enumerated, dir);
}

void dir_free(Dir *dir) {
    all_dirs = g_list_remove(all_dirs, dir);
    if (!dir) return;
    if (dir->cancel) g_cancellable_cancel(dir->cancel);
    g_clear_object(&dir->cancel);
    if (dir->monitor) {
        g_signal_handlers_disconnect_by_data(dir->monitor, dir);
        g_file_monitor_cancel(dir->monitor);
        g_clear_object(&dir->monitor);
    }
    g_object_unref(dir->store);
    g_hash_table_unref(dir->rows);
    g_hash_table_unref(dir->cut);
    g_clear_object(&dir->location);
    g_free(dir->virtual_kind);
    g_free(dir);
}
