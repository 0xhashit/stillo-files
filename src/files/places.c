// Starred files (a plain list of URIs in ~/.local/share/stillo/files/starred, no tracker) and bookmarks
// (~/.config/gtk-3.0/bookmarks, which GTK's file chooser and other file managers share).
#include "files.h"
#include <string.h>

/* ---- starred ---- */
static GPtrArray *starred; /* uris */

static char *starred_path(void) {
    return g_build_filename(g_get_user_data_dir(), "stillo", "files", "starred", NULL);
}

static void starred_load(void) {
    if (starred) return;
    starred = g_ptr_array_new_with_free_func(g_free);
    g_autofree char *path = starred_path();
    g_autofree char *text = NULL;
    if (!g_file_get_contents(path, &text, NULL, NULL)) return;
    g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
    for (char **l = lines; *l; l++)
        if (**l) g_ptr_array_add(starred, g_strdup(*l));
}

static void starred_save(void) {
    g_autofree char *path = starred_path();
    g_autofree char *dir = g_path_get_dirname(path);
    g_mkdir_with_parents(dir, 0700);
    GString *s = g_string_new(NULL);
    for (guint i = 0; i < starred->len; i++) g_string_append_printf(s, "%s\n", (char *)starred->pdata[i]);
    g_file_set_contents(path, s->str, (gssize)s->len, NULL);
    g_string_free(s, TRUE);
}

static int starred_index(const char *uri) {
    for (guint i = 0; i < starred->len; i++)
        if (g_str_equal(starred->pdata[i], uri)) return (int)i;
    return -1;
}

gboolean starred_has(GFile *file) {
    starred_load();
    g_autofree char *uri = g_file_get_uri(file);
    return starred_index(uri) >= 0;
}

void starred_set(GFile *file, gboolean on) {
    starred_load();
    g_autofree char *uri = g_file_get_uri(file);
    int i = starred_index(uri);
    if (on && i < 0) g_ptr_array_add(starred, g_steal_pointer(&uri));
    else if (!on && i >= 0) g_ptr_array_remove_index(starred, (guint)i);
    else return;
    starred_save();
}

GList *starred_list(void) {
    starred_load();
    GList *out = NULL;
    for (guint i = 0; i < starred->len; i++) out = g_list_prepend(out, g_file_new_for_uri(starred->pdata[i]));
    return g_list_reverse(out);
}

void starred_rename(GFile *from, GFile *to) {
    starred_load();
    g_autofree char *a = g_file_get_uri(from);
    int i = starred_index(a);
    if (i < 0) return;
    g_free(starred->pdata[i]);
    starred->pdata[i] = g_file_get_uri(to);
    starred_save();
}

/* ---- bookmarks ---- */
static char *bookmarks_path(void) {
    return g_build_filename(g_get_user_config_dir(), "gtk-3.0", "bookmarks", NULL);
}

static void bookmark_free(gpointer p) {
    Bookmark *b = p;
    if (!b) return;
    g_clear_object(&b->file);
    g_free(b->label);
    g_free(b);
}

GPtrArray *bookmarks_load(void) {
    GPtrArray *out = g_ptr_array_new_with_free_func(bookmark_free);
    g_autofree char *path = bookmarks_path();
    g_autofree char *text = NULL;
    if (!g_file_get_contents(path, &text, NULL, NULL)) return out;
    g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
    for (char **l = lines; *l; l++) {
        if (!**l) continue;
        char *space = strchr(*l, ' ');
        Bookmark *b = g_new0(Bookmark, 1);
        if (space) {
            *space = 0;
            b->label = g_strdup(space + 1);
        }
        b->file = g_file_new_for_uri(*l);
        g_ptr_array_add(out, b);
    }
    return out;
}

static void bookmarks_save(GPtrArray *list) {
    GString *s = g_string_new(NULL);
    for (guint i = 0; i < list->len; i++) {
        Bookmark *b = list->pdata[i];
        g_autofree char *uri = g_file_get_uri(b->file);
        g_string_append(s, uri);
        if (b->label && *b->label) g_string_append_printf(s, " %s", b->label);
        g_string_append_c(s, '\n');
    }
    g_autofree char *path = bookmarks_path();
    g_autofree char *dir = g_path_get_dirname(path);
    g_mkdir_with_parents(dir, 0700);
    g_file_set_contents(path, s->str, (gssize)s->len, NULL);
    g_string_free(s, TRUE);
}

static int bookmark_index(GPtrArray *list, GFile *file) {
    for (guint i = 0; i < list->len; i++)
        if (g_file_equal(((Bookmark *)list->pdata[i])->file, file)) return (int)i;
    return -1;
}

gboolean bookmarks_has(GFile *file) {
    g_autoptr(GPtrArray) list = bookmarks_load();
    return bookmark_index(list, file) >= 0;
}

void bookmarks_add(GFile *file) {
    g_autoptr(GPtrArray) list = bookmarks_load();
    if (bookmark_index(list, file) >= 0) return;
    Bookmark *b = g_new0(Bookmark, 1);
    b->file = g_object_ref(file);
    g_ptr_array_add(list, b);
    bookmarks_save(list);
}

void bookmarks_remove(GFile *file) {
    g_autoptr(GPtrArray) list = bookmarks_load();
    int i = bookmark_index(list, file);
    if (i < 0) return;
    g_ptr_array_remove_index(list, (guint)i);
    bookmarks_save(list);
}

void bookmarks_rename(GFile *file, const char *label) {
    g_autoptr(GPtrArray) list = bookmarks_load();
    int i = bookmark_index(list, file);
    if (i < 0) return;
    Bookmark *b = list->pdata[i];
    g_free(b->label);
    b->label = g_strdup(label);
    bookmarks_save(list);
}

void bookmarks_move(GFile *file, int position) {
    g_autoptr(GPtrArray) list = bookmarks_load();
    int i = bookmark_index(list, file);
    if (i < 0) return;
    Bookmark *b = list->pdata[i];
    list->pdata[i] = NULL;
    g_ptr_array_remove_index(list, (guint)i); /* frees NULL: nothing */
    position = CLAMP(position, 0, (int)list->len);
    g_ptr_array_insert(list, position, b);
    bookmarks_save(list);
}

GFileMonitor *bookmarks_monitor(void) {
    g_autofree char *path = bookmarks_path();
    g_autoptr(GFile) file = g_file_new_for_path(path);
    return g_file_monitor_file(file, G_FILE_MONITOR_NONE, NULL, NULL);
}
