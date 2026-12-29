// Thumbnails, following the freedesktop thumbnail spec: read ~/.cache/thumbnails, make missing ones with
// gdk-pixbuf or an installed thumbnailer (/usr/share/thumbnailers) and write them back. Two workers at most,
// a thumbnailer gets 10 s and 1 GiB of address space, and the in-memory cache holds at most CACHE_MAX images.
#include "files.h"
#include "../settings/app-preferences.h"
#include <errno.h>
#include <glib/gstdio.h>
#include <signal.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#define CACHE_MAX 256
#define THUMB_SIZE 256

typedef struct {
    GdkPixbuf *pixbuf;
    guint64 mtime;
    GList *link;
} Entry;

typedef struct {
    char *uri, *path, *type;
    guint64 mtime;
    GdkPixbuf *result;
} Job;

typedef struct {
    char *exec;
    char **types;
} Thumbnailer;

static GHashTable *cache;      /* uri -> Entry */
static GQueue lru;             /* uris, most recent first */
static GHashTable *pending;    /* uri */
static GHashTable *failed;     /* "uri\nmtime" */
static GThreadPool *pool;
static GPtrArray *thumbnailers;
static GHashTable *pixbuf_types;
static ThumbReadyFn ready_fn;
static gpointer ready_data;

static void entry_free(gpointer p) {
    Entry *e = p;
    g_clear_object(&e->pixbuf);
    g_free(e);
}

static const char *thumbnailer_for(const char *type) {
    for (guint i = 0; thumbnailers && i < thumbnailers->len; i++) {
        Thumbnailer *t = thumbnailers->pdata[i];
        for (char **m = t->types; m && *m; m++)
            if (g_str_equal(*m, type)) return t->exec;
    }
    return NULL;
}

static void load_thumbnailers(void) {
    thumbnailers = g_ptr_array_new();
    const char *const *dirs = g_get_system_data_dirs();
    for (int d = -1; d < 0 || dirs[d]; d++) {
        const char *base = d < 0 ? g_get_user_data_dir() : dirs[d];
        g_autofree char *path = g_build_filename(base, "thumbnailers", NULL);
        g_autoptr(GDir) dir = g_dir_open(path, 0, NULL);
        const char *name;
        while (dir && (name = g_dir_read_name(dir))) {
            if (!g_str_has_suffix(name, ".thumbnailer")) continue;
            g_autofree char *file = g_build_filename(path, name, NULL);
            g_autoptr(GKeyFile) kf = g_key_file_new();
            if (!g_key_file_load_from_file(kf, file, 0, NULL)) continue;
            char *exec = g_key_file_get_string(kf, "Thumbnailer Entry", "Exec", NULL);
            char **types = g_key_file_get_string_list(kf, "Thumbnailer Entry", "MimeType", NULL, NULL);
            if (!exec || !types) {
                g_free(exec);
                g_strfreev(types);
                continue;
            }
            Thumbnailer *t = g_new0(Thumbnailer, 1);
            t->exec = exec;
            t->types = types;
            g_ptr_array_add(thumbnailers, t);
        }
    }
    pixbuf_types = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    GSList *formats = gdk_pixbuf_get_formats();
    for (GSList *l = formats; l; l = l->next) {
        char **types = gdk_pixbuf_format_get_mime_types(l->data);
        for (char **m = types; m && *m; m++) g_hash_table_add(pixbuf_types, g_strdup(*m));
        g_strfreev(types);
    }
    g_slist_free(formats);
}

static char *thumb_path(const char *uri, const char *size) {
    g_autofree char *md5 = g_compute_checksum_for_string(G_CHECKSUM_MD5, uri, -1);
    g_autofree char *name = g_strconcat(md5, ".png", NULL);
    return g_build_filename(g_get_user_cache_dir(), "thumbnails", size, name, NULL);
}

static GdkPixbuf *load_valid(const char *path, const char *uri, guint64 mtime) {
    if (!g_file_test(path, G_FILE_TEST_EXISTS)) return NULL;
    GdkPixbuf *pb = gdk_pixbuf_new_from_file(path, NULL);
    if (!pb) return NULL;
    const char *tu = gdk_pixbuf_get_option(pb, "tEXt::Thumb::URI");
    const char *tm = gdk_pixbuf_get_option(pb, "tEXt::Thumb::MTime");
    if ((tu && !g_str_equal(tu, uri)) || (tm && g_ascii_strtoull(tm, NULL, 10) != mtime)) {
        g_object_unref(pb);
        return NULL;
    }
    return pb;
}

static void save(GdkPixbuf *pb, const char *uri, guint64 mtime) {
    g_autofree char *path = thumb_path(uri, "large");
    g_autofree char *dir = g_path_get_dirname(path);
    g_mkdir_with_parents(dir, 0700);
    g_autofree char *tmp = g_strdup_printf("%s.stillo-%d", path, (int)getpid());
    g_autofree char *mt = g_strdup_printf("%" G_GUINT64_FORMAT, mtime);
    if (gdk_pixbuf_save(pb, tmp, "png", NULL, "tEXt::Thumb::URI", uri, "tEXt::Thumb::MTime", mt, NULL))
        g_rename(tmp, path);
    else
        g_unlink(tmp);
}

static void mark_failed(const char *uri, guint64 mtime) {
    /* A 1x1 image in fail/stillo-files, as the spec suggests, so no later run tries it again. */
    g_autofree char *md5 = g_compute_checksum_for_string(G_CHECKSUM_MD5, uri, -1);
    g_autofree char *name = g_strconcat(md5, ".png", NULL);
    g_autofree char *path = g_build_filename(g_get_user_cache_dir(), "thumbnails", "fail", "stillo-files", name, NULL);
    g_autofree char *dir = g_path_get_dirname(path);
    g_mkdir_with_parents(dir, 0700);
    g_autoptr(GdkPixbuf) pb = gdk_pixbuf_new(GDK_COLORSPACE_RGB, TRUE, 8, 1, 1);
    gdk_pixbuf_fill(pb, 0);
    g_autofree char *mt = g_strdup_printf("%" G_GUINT64_FORMAT, mtime);
    gdk_pixbuf_save(pb, path, "png", NULL, "tEXt::Thumb::URI", uri, "tEXt::Thumb::MTime", mt, NULL);
}

static gboolean known_failure(const char *uri, guint64 mtime) {
    g_autofree char *md5 = g_compute_checksum_for_string(G_CHECKSUM_MD5, uri, -1);
    g_autofree char *name = g_strconcat(md5, ".png", NULL);
    g_autofree char *path = g_build_filename(g_get_user_cache_dir(), "thumbnails", "fail", "stillo-files", name, NULL);
    GdkPixbuf *pb = load_valid(path, uri, mtime);
    if (pb) g_object_unref(pb);
    return pb != NULL;
}

static void limit_child(gpointer data) {
    (void)data;
    struct rlimit as = {1UL << 30, 1UL << 30};
    setrlimit(RLIMIT_AS, &as);
    setpriority(PRIO_PROCESS, 0, 10);
}

/* Thumbnailers run under a 1 GiB address-space limit. GStreamer-based ones scan plugins on first use, and the
 * CUDA plugin aborts under that limit: give them their own plugin registry (so a failed scan is never recorded in
 * the user's own one, which other apps use) and no CUDA devices. */
static char **thumbnailer_env(void) {
    static char **env;
    if (g_once_init_enter(&env)) {
        char **e = fg_host_environment();
        g_autofree char *reg = g_build_filename(g_get_user_cache_dir(), "stillo-files", "gst-registry.bin", NULL);
        g_autofree char *dir = g_path_get_dirname(reg);
        g_mkdir_with_parents(dir, 0700);
        e = g_environ_setenv(e, "GST_REGISTRY_1_0", reg, TRUE);
        e = g_environ_setenv(e, "CUDA_VISIBLE_DEVICES", "", TRUE);
        g_once_init_leave(&env, e);
    }
    return env;
}

static GdkPixbuf *run_thumbnailer(const char *exec, Job *job) {
    g_autofree char *out = g_strdup_printf("%s/stillo-thumb-%d-%p.png", g_get_tmp_dir(), (int)getpid(), (void *)job);
    GString *cmd = g_string_new(NULL);
    for (const char *p = exec; *p; p++) {
        if (*p != '%' || !p[1]) {
            g_string_append_c(cmd, *p);
            continue;
        }
        p++;
        g_autofree char *q = NULL;
        if (*p == 'i') q = g_shell_quote(job->path ? job->path : "");
        else if (*p == 'u') q = g_shell_quote(job->uri);
        else if (*p == 'o') q = g_shell_quote(out);
        else if (*p == 's') q = g_strdup_printf("%d", THUMB_SIZE);
        else if (*p == '%') q = g_strdup("%");
        if (q) g_string_append(cmd, q);
    }
    g_autofree char *line = g_string_free(cmd, FALSE);
    char **argv = NULL;
    if (!g_shell_parse_argv(line, NULL, &argv, NULL)) return NULL;
    GPid pid = 0;
    gboolean ok = g_spawn_async(NULL, argv, thumbnailer_env(),
                                G_SPAWN_SEARCH_PATH | G_SPAWN_DO_NOT_REAP_CHILD | G_SPAWN_STDOUT_TO_DEV_NULL |
                                    G_SPAWN_STDERR_TO_DEV_NULL,
                                limit_child, NULL, &pid, NULL);
    g_strfreev(argv);
    if (!ok) return NULL;
    int status = 0;
    gint64 deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
    for (;;) {
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) break;
        if (r < 0 && errno != EINTR) break;
        if (g_get_monotonic_time() > deadline) {
            kill(pid, SIGKILL);
            waitpid(pid, &status, 0);
            status = -1;
            break;
        }
        g_usleep(20000);
    }
    GdkPixbuf *pb = NULL;
    if (status == 0) pb = gdk_pixbuf_new_from_file(out, NULL);
    g_unlink(out);
    return pb;
}

static GdkPixbuf *fit(GdkPixbuf *pb) {
    int w = gdk_pixbuf_get_width(pb), h = gdk_pixbuf_get_height(pb);
    if (w <= THUMB_SIZE && h <= THUMB_SIZE) return g_object_ref(pb);
    double s = (double)THUMB_SIZE / MAX(w, h);
    return gdk_pixbuf_scale_simple(pb, MAX(1, (int)(w * s)), MAX(1, (int)(h * s)), GDK_INTERP_BILINEAR);
}

static void work(gpointer data, gpointer unused) {
    (void)unused;
    Job *job = data;
    g_autofree char *large = thumb_path(job->uri, "large");
    g_autofree char *normal = thumb_path(job->uri, "normal");
    g_autofree char *xlarge = thumb_path(job->uri, "x-large");
    GdkPixbuf *pb = load_valid(large, job->uri, job->mtime);
    if (!pb) pb = load_valid(xlarge, job->uri, job->mtime);
    if (!pb) pb = load_valid(normal, job->uri, job->mtime);
    if (!pb && !known_failure(job->uri, job->mtime)) {
        if (job->path && g_hash_table_contains(pixbuf_types, job->type)) {
            g_autoptr(GError) error = NULL;
            pb = gdk_pixbuf_new_from_file_at_scale(job->path, THUMB_SIZE, THUMB_SIZE, TRUE, &error);
            if (pb) {
                GdkPixbuf *rotated = gdk_pixbuf_apply_embedded_orientation(pb);
                g_object_unref(pb);
                pb = rotated;
            }
        }
        const char *exec = pb ? NULL : thumbnailer_for(job->type);
        if (exec) pb = run_thumbnailer(exec, job);
        if (pb) {
            GdkPixbuf *small = fit(pb);
            g_object_unref(pb);
            pb = small;
            save(pb, job->uri, job->mtime);
        } else {
            mark_failed(job->uri, job->mtime);
        }
    }
    if (pb) {
        job->result = fit(pb);
        g_object_unref(pb);
    }
}

static void job_free(Job *job) {
    g_free(job->uri);
    g_free(job->path);
    g_free(job->type);
    g_clear_object(&job->result);
    g_free(job);
}

static void trim(void) {
    while (g_queue_get_length(&lru) > CACHE_MAX) {
        char *uri = g_queue_pop_tail(&lru);
        g_hash_table_remove(cache, uri);
        g_free(uri);
    }
}

static gboolean deliver(gpointer data) {
    Job *job = data;
    g_hash_table_remove(pending, job->uri);
    if (job->result) {
        Entry *old = g_hash_table_lookup(cache, job->uri);
        if (old) {
            char *u = old->link->data;
            g_queue_delete_link(&lru, old->link);
            g_hash_table_remove(cache, job->uri);
            g_free(u);
        }
        Entry *e = g_new0(Entry, 1);
        e->pixbuf = g_steal_pointer(&job->result);
        e->mtime = job->mtime;
        g_queue_push_head(&lru, g_strdup(job->uri));
        e->link = lru.head;
        g_hash_table_insert(cache, g_strdup(job->uri), e);
        trim();
        g_autoptr(GFile) file = g_file_new_for_uri(job->uri);
        if (ready_fn) ready_fn(file, ready_data);
    } else {
        g_hash_table_add(failed, g_strdup_printf("%s\n%" G_GUINT64_FORMAT, job->uri, job->mtime));
    }
    job_free(job);
    return G_SOURCE_REMOVE;
}

static void work_and_deliver(gpointer data, gpointer unused) {
    work(data, unused);
    g_idle_add(deliver, data);
}

void thumbs_init(ThumbReadyFn ready, gpointer data) {
    ready_fn = ready;
    ready_data = data;
    cache = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, entry_free);
    pending = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    failed = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    g_queue_init(&lru);
    load_thumbnailers();
    pool = g_thread_pool_new(work_and_deliver, NULL, 2, FALSE, NULL);
}

static const char *content_type(GFileInfo *info) {
    const char *t = g_file_info_get_attribute_string(info, G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE);
    return t ? t : g_file_info_get_attribute_string(info, G_FILE_ATTRIBUTE_STANDARD_FAST_CONTENT_TYPE);
}

gboolean thumbs_can(GFileInfo *info) {
    if (!info || !pool || g_file_info_get_file_type(info) != G_FILE_TYPE_REGULAR) return FALSE;
    if (g_file_info_get_size(info) <= 0) return FALSE;
    const char *type = content_type(info);
    if (!type) return FALSE;
    if (g_hash_table_contains(pixbuf_types, type)) return g_file_info_get_size(info) < 200 * 1024 * 1024;
    return thumbnailer_for(type) != NULL;
}

GdkPixbuf *thumbs_lookup(GFile *file, GFileInfo *info) {
    if (!cache || !info) return NULL;
    g_autofree char *uri = g_file_get_uri(file);
    guint64 mtime = g_file_info_get_attribute_uint64(info, G_FILE_ATTRIBUTE_TIME_MODIFIED);
    Entry *e = g_hash_table_lookup(cache, uri);
    if (e && e->mtime == mtime) {
        if (lru.head != e->link) {
            g_queue_unlink(&lru, e->link);
            g_queue_push_head_link(&lru, e->link);
        }
        return e->pixbuf;
    }
    if (g_hash_table_contains(pending, uri) || !thumbs_can(info)) return NULL;
    g_autofree char *key = g_strdup_printf("%s\n%" G_GUINT64_FORMAT, uri, mtime);
    if (g_hash_table_contains(failed, key)) return NULL;
    /* Remote files: only small ones, so browsing a share does not download it. */
    g_autofree char *path = g_file_get_path(file);
    if (!path && g_file_info_get_size(info) > 8 * 1024 * 1024) return NULL;
    if (path && strstr(path, "/.cache/thumbnails/")) return NULL;
    Job *job = g_new0(Job, 1);
    job->uri = g_strdup(uri);
    job->path = g_steal_pointer(&path);
    job->type = g_strdup(content_type(info));
    job->mtime = mtime;
    g_hash_table_add(pending, g_strdup(uri));
    g_thread_pool_push(pool, job, NULL);
    return NULL;
}

/* ---- drawing ---- */
static GHashTable *icon_cache; /* "icon\nsize\nscale" -> cairo_surface_t */

static cairo_surface_t *pixbuf_surface(GdkPixbuf *pb, int size, int scale, GdkWindow *window) {
    g_autofree char *key = g_strdup_printf("stillo-surface-%d-%d", size, scale);
    cairo_surface_t *s = g_object_get_data(G_OBJECT(pb), key);
    if (s) return s;
    int w = gdk_pixbuf_get_width(pb), h = gdk_pixbuf_get_height(pb);
    int px = size * scale;
    double f = MIN((double)px / w, (double)px / h);
    if (f > 1) f = 1;
    g_autoptr(GdkPixbuf) scaled = gdk_pixbuf_scale_simple(pb, MAX(1, (int)(w * f)), MAX(1, (int)(h * f)),
                                                          GDK_INTERP_BILINEAR);
    s = gdk_cairo_surface_create_from_pixbuf(scaled, scale, window);
    g_object_set_data_full(G_OBJECT(pb), key, s, (GDestroyNotify)cairo_surface_destroy);
    return s;
}

cairo_surface_t *icon_surface(GtkWidget *widget, GFile *file, GFileInfo *info, GIcon *icon, int size,
                              gboolean thumbs) {
    int scale = gtk_widget_get_scale_factor(widget);
    GdkWindow *window = gtk_widget_get_window(widget);
    if (thumbs && file && info) {
        GdkPixbuf *pb = thumbs_lookup(file, info);
        if (pb) return cairo_surface_reference(pixbuf_surface(pb, size, scale, window));
    }
    if (!icon_cache) icon_cache = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                                       (GDestroyNotify)cairo_surface_destroy);
    g_autofree char *name = icon ? g_icon_to_string(icon) : g_strdup("text-x-generic");
    g_autofree char *key = g_strdup_printf("%s\n%d\n%d", name, size, scale);
    cairo_surface_t *s = g_hash_table_lookup(icon_cache, key);
    if (s) return cairo_surface_reference(s);
    GtkIconTheme *theme = gtk_icon_theme_get_default();
    g_autoptr(GtkIconInfo) ii = icon ? gtk_icon_theme_lookup_by_gicon_for_scale(theme, icon, size, scale,
                                                                                GTK_ICON_LOOKUP_FORCE_SIZE)
                                     : NULL;
    if (!ii) ii = gtk_icon_theme_lookup_icon_for_scale(theme, "text-x-generic", size, scale, GTK_ICON_LOOKUP_FORCE_SIZE);
    if (!ii) return NULL;
    s = gtk_icon_info_load_surface(ii, window, NULL);
    if (!s) return NULL;
    g_hash_table_insert(icon_cache, g_steal_pointer(&key), s);
    return cairo_surface_reference(s);
}
