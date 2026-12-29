// Search by name: one worker thread walks the folder tree breadth first and reports matches as it finds them.
// No indexer, no daemon: nothing runs when no search is open. It stays on the starting file system, follows no
// links, skips hidden folders (unless hidden files are shown) and build trees, and stops after MAX_RESULTS
// matches, MAX_VISITED entries or MAX_SECONDS.
#include "files.h"
#include <glib/gstdio.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#define MAX_RESULTS 2000
#define MAX_VISITED 600000
#define MAX_SECONDS 40

struct Search {
    GCancellable *cancel;
    GFile *root;
    char **words;
    gboolean hidden;
    SearchHitFn hit;
    SearchDoneFn done;
    gpointer data;
    GAsyncQueue *queue; /* GFile with "info" data */
    guint flush_id;
    gboolean finished, truncated;
    gint refs;
};

static void unref(Search *s) {
    if (!g_atomic_int_dec_and_test(&s->refs)) return;
    g_object_unref(s->cancel);
    g_object_unref(s->root);
    g_strfreev(s->words);
    GFile *f;
    while ((f = g_async_queue_try_pop(s->queue))) g_object_unref(f);
    g_async_queue_unref(s->queue);
    g_free(s);
}

static char *fold(const char *text) {
    g_autofree char *norm = g_utf8_normalize(text, -1, G_NORMALIZE_NFKD);
    if (!norm) return g_utf8_casefold(text, -1);
    /* drop combining marks, so "cafe" finds "café" */
    GString *out = g_string_new(NULL);
    for (const char *p = norm; *p; p = g_utf8_next_char(p)) {
        gunichar c = g_utf8_get_char(p);
        if (g_unichar_ismark(c)) continue;
        g_string_append_unichar(out, c);
    }
    char *folded = g_utf8_casefold(out->str, -1);
    g_string_free(out, TRUE);
    return folded;
}

static gboolean matches(Search *s, const char *name) {
    g_autofree char *f = fold(name);
    for (char **w = s->words; *w; w++)
        if (!strstr(f, *w)) return FALSE;
    return TRUE;
}

static gboolean skip_dir(Search *s, const char *name) {
    if (!s->hidden && name[0] == '.') return TRUE;
    static const char *const heavy[] = {"node_modules", "__pycache__", ".git", ".cache", ".ccache", ".cargo",
                                        ".rustup", ".npm", ".gradle", ".m2", ".local/share/Trash", "Trash", NULL};
    for (int i = 0; heavy[i]; i++)
        if (g_str_equal(name, heavy[i])) return TRUE;
    return FALSE;
}

static gpointer crawl(gpointer data) {
    Search *s = data;
    GQueue dirs = G_QUEUE_INIT;
    g_queue_push_tail(&dirs, g_object_ref(s->root));
    g_autoptr(GFileInfo) rinfo = g_file_query_info(s->root, "unix::device", 0, NULL, NULL);
    guint32 device = rinfo ? g_file_info_get_attribute_uint32(rinfo, "unix::device") : 0;
    gint64 deadline = g_get_monotonic_time() + MAX_SECONDS * G_USEC_PER_SEC;
    int visited = 0, found = 0;
    GFile *dir;
    while ((dir = g_queue_pop_head(&dirs))) {
        if (g_cancellable_is_cancelled(s->cancel) || found >= MAX_RESULTS || visited >= MAX_VISITED ||
            g_get_monotonic_time() > deadline) {
            s->truncated = !g_cancellable_is_cancelled(s->cancel);
            g_object_unref(dir);
            break;
        }
        g_autoptr(GFileEnumerator) en = g_file_enumerate_children(
            dir, "standard::name,standard::display-name,standard::type,standard::is-hidden,standard::is-backup,"
                 "standard::is-symlink,unix::device",
            G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, s->cancel, NULL);
        GFileInfo *ci;
        while (en && (ci = g_file_enumerator_next_file(en, s->cancel, NULL))) {
            visited++;
            const char *name = g_file_info_get_display_name(ci);
            if (!name) name = g_file_info_get_name(ci);
            gboolean hidden = g_file_info_get_attribute_boolean(ci, G_FILE_ATTRIBUTE_STANDARD_IS_HIDDEN) || g_file_info_get_attribute_boolean(ci, G_FILE_ATTRIBUTE_STANDARD_IS_BACKUP);
            if (hidden && !s->hidden) {
                g_object_unref(ci);
                continue;
            }
            GFile *child = g_file_enumerator_get_child(en, ci);
            if (name && matches(s, name)) {
                GFileInfo *full = g_file_query_info(child, dir_query_attributes(), 0, s->cancel, NULL);
                if (full) {
                    g_object_set_data_full(G_OBJECT(child), "info", full, g_object_unref);
                    g_async_queue_push(s->queue, g_object_ref(child));
                    found++;
                }
            }
            if (g_file_info_get_file_type(ci) == G_FILE_TYPE_DIRECTORY && !g_file_info_get_is_symlink(ci) &&
                !skip_dir(s, g_file_info_get_name(ci)) &&
                (!device || !g_file_info_has_attribute(ci, "unix::device") ||
                 g_file_info_get_attribute_uint32(ci, "unix::device") == device))
                g_queue_push_tail(&dirs, g_object_ref(child));
            g_object_unref(child);
            g_object_unref(ci);
            if (found >= MAX_RESULTS) break;
        }
        g_object_unref(dir);
    }
    g_queue_clear_full(&dirs, g_object_unref);
    g_atomic_int_set(&s->finished, TRUE);
    unref(s);
    return NULL;
}

static gboolean flush(gpointer data) {
    Search *s = data;
    if (g_cancellable_is_cancelled(s->cancel)) {
        s->flush_id = 0;
        unref(s);
        return G_SOURCE_REMOVE;
    }
    gboolean finished = g_atomic_int_get(&s->finished);
    GFile *f;
    int n = 0;
    while (n < 400 && (f = g_async_queue_try_pop(s->queue))) {
        GFileInfo *info = g_object_get_data(G_OBJECT(f), "info");
        if (info && s->hit) s->hit(f, info, s->data);
        g_object_unref(f);
        n++;
    }
    if (finished && g_async_queue_length(s->queue) == 0) {
        s->flush_id = 0;
        if (s->done) s->done(s->truncated, s->data);
        unref(s);
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
}

/* ---- the optional name index (Settings key search-index, off by default) ----
 * A plain text file of paths under the home folder, one per line, written by a low-priority thread at most once an
 * hour while Stillo Files runs. Searching reads it line by line, so memory use stays flat however large it is; each
 * hit is checked on disk before it is shown. Nothing runs in the background when Stillo Files is closed. */
#define INDEX_MAX_ENTRIES 1500000
#define INDEX_MAX_AGE (60 * 60)

static gint index_building;

static char *index_path(void) {
    return g_build_filename(g_get_user_cache_dir(), "stillo-files", "names.idx", NULL);
}

gboolean search_index_enabled(void) {
    return files_settings() && g_settings_get_boolean(files_settings(), "search-index");
}

static gboolean index_fresh(void) {
    g_autofree char *path = index_path();
    GStatBuf st;
    return g_stat(path, &st) == 0 && (gint64)st.st_mtime > g_get_real_time() / G_USEC_PER_SEC - INDEX_MAX_AGE;
}

static gpointer build_index(gpointer data) {
    (void)data;
    /* idle CPU and disk priority for this thread only */
    setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 19);
#ifdef SYS_ioprio_set
    syscall(SYS_ioprio_set, 1 /* IOPRIO_WHO_PROCESS */, 0, (3 << 13) /* IOPRIO_CLASS_IDLE */);
#endif
    g_autofree char *path = index_path();
    g_autofree char *tmp = g_strconcat(path, ".new", NULL);
    g_autofree char *dir = g_path_get_dirname(path);
    g_mkdir_with_parents(dir, 0700);
    FILE *out = g_fopen(tmp, "w");
    if (!out) {
        g_atomic_int_set(&index_building, 0);
        return NULL;
    }
    const char *home = g_get_home_dir();
    fprintf(out, "stillo-files-index 1\t%s\n", home);
    Search skip = {.hidden = FALSE};
    GQueue dirs = G_QUEUE_INIT;
    g_queue_push_tail(&dirs, g_file_new_for_path(home));
    g_autoptr(GFile) root = g_file_new_for_path(home);
    g_autoptr(GFileInfo) rinfo = g_file_query_info(root, "unix::device", 0, NULL, NULL);
    guint32 device = rinfo ? g_file_info_get_attribute_uint32(rinfo, "unix::device") : 0;
    int entries = 0;
    GFile *d;
    while ((d = g_queue_pop_head(&dirs))) {
        g_autoptr(GFileEnumerator) en = entries < INDEX_MAX_ENTRIES && search_index_enabled()
            ? g_file_enumerate_children(d, "standard::name,standard::type,standard::is-hidden,standard::is-backup,"
                                           "standard::is-symlink,unix::device", G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS,
                                        NULL, NULL)
            : NULL;
        GFileInfo *ci;
        while (en && (ci = g_file_enumerator_next_file(en, NULL, NULL))) {
            const char *name = g_file_info_get_name(ci);
            gboolean hidden = g_file_info_get_attribute_boolean(ci, G_FILE_ATTRIBUTE_STANDARD_IS_HIDDEN) || g_file_info_get_attribute_boolean(ci, G_FILE_ATTRIBUTE_STANDARD_IS_BACKUP);
            GFile *child = hidden ? NULL : g_file_get_child(d, name);
            if (child) {
                g_autofree char *rel = g_file_get_relative_path(root, child);
                if (rel && !strchr(rel, '\n')) {
                    fputs(rel, out);
                    fputc('\n', out);
                    entries++;
                }
                if (g_file_info_get_file_type(ci) == G_FILE_TYPE_DIRECTORY && !g_file_info_get_is_symlink(ci) &&
                    !skip_dir(&skip, name) &&
                    (!device || g_file_info_get_attribute_uint32(ci, "unix::device") == device))
                    g_queue_push_tail(&dirs, g_object_ref(child));
                g_object_unref(child);
            }
            g_object_unref(ci);
            if (entries >= INDEX_MAX_ENTRIES) break;
        }
        g_object_unref(d);
    }
    g_queue_clear_full(&dirs, g_object_unref);
    gboolean ok = fclose(out) == 0 && search_index_enabled();
    if (ok) g_rename(tmp, path);
    else g_unlink(tmp);
    g_atomic_int_set(&index_building, 0);
    return NULL;
}

void search_index_update(void) {
    if (!search_index_enabled()) {
        g_autofree char *path = index_path();
        g_unlink(path);
        return;
    }
    if (index_fresh() || !g_atomic_int_compare_and_exchange(&index_building, 0, 1)) return;
    g_thread_unref(g_thread_new("stillo-index", build_index, NULL));
}

/* Search through the index: paths below the search root whose name matches. */
static gpointer scan_index(gpointer data) {
    Search *s = data;
    g_autofree char *path = index_path();
    FILE *in = g_fopen(path, "r");
    char line[4096];
    g_autofree char *home = NULL;
    if (in && fgets(line, sizeof line, in) && g_str_has_prefix(line, "stillo-files-index 1\t")) {
        home = g_strstrip(g_strdup(line + strlen("stillo-files-index 1\t")));
    }
    g_autoptr(GFile) homef = home ? g_file_new_for_path(home) : NULL;
    g_autofree char *prefix = homef ? g_file_get_relative_path(homef, s->root) : NULL; /* NULL: root is home */
    gsize plen = prefix ? strlen(prefix) : 0;
    int found = 0, n = 0;
    while (homef && fgets(line, sizeof line, in)) {
        if ((++n & 4095) == 0 && g_cancellable_is_cancelled(s->cancel)) break;
        line[strcspn(line, "\n")] = 0;
        if (plen && (strncmp(line, prefix, plen) != 0 || line[plen] != '/')) continue;
        const char *base = strrchr(line, '/');
        base = base ? base + 1 : line;
        if (!matches(s, base)) continue;
        GFile *child = g_file_resolve_relative_path(homef, line);
        GFileInfo *full = g_file_query_info(child, dir_query_attributes(), 0, s->cancel, NULL);
        if (full) {
            g_object_set_data_full(G_OBJECT(child), "info", full, g_object_unref);
            g_async_queue_push(s->queue, child);
            if (++found >= MAX_RESULTS) {
                s->truncated = TRUE;
                break;
            }
        } else {
            g_object_unref(child);
        }
    }
    if (in) fclose(in);
    g_atomic_int_set(&s->finished, TRUE);
    unref(s);
    return NULL;
}

static gboolean index_covers(GFile *root, gboolean hidden) {
    if (hidden || !search_index_enabled()) return FALSE;
    g_autofree char *path = index_path();
    if (!g_file_test(path, G_FILE_TEST_EXISTS)) return FALSE;
    g_autoptr(GFile) home = g_file_new_for_path(g_get_home_dir());
    return g_file_equal(root, home) || g_file_has_prefix(root, home);
}

Search *search_start(GFile *root, const char *query, gboolean hidden, SearchHitFn hit, SearchDoneFn done,
                     gpointer data) {
    Search *s = g_new0(Search, 1);
    s->refs = 2; /* the worker and the flush timer */
    s->cancel = g_cancellable_new();
    s->root = g_object_ref(root);
    g_autofree char *folded = fold(query);
    g_auto(GStrv) parts = g_strsplit_set(folded, " \t", -1);
    GPtrArray *words = g_ptr_array_new();
    for (char **p = parts; *p; p++)
        if (**p) g_ptr_array_add(words, g_strdup(*p));
    g_ptr_array_add(words, NULL);
    s->words = (char **)g_ptr_array_free(words, FALSE);
    s->hidden = hidden;
    s->hit = hit;
    s->done = done;
    s->data = data;
    s->queue = g_async_queue_new();
    s->flush_id = g_timeout_add(120, flush, s);
    if (index_covers(root, hidden)) {
        g_thread_unref(g_thread_new("stillo-search", scan_index, s));
        search_index_update(); /* refresh it if it is over an hour old */
    } else {
        g_thread_unref(g_thread_new("stillo-search", crawl, s));
    }
    return s;
}

void search_cancel(Search *s) {
    if (!s) return;
    s->hit = NULL;
    s->done = NULL;
    g_cancellable_cancel(s->cancel);
}
