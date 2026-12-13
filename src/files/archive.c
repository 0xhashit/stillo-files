// Compress and extract with libarchive. Extraction is "smart" like Nautilus: an archive holding one top-level item
// extracts as that item, anything else goes into a folder named after the archive. Paths that leave the target
// (absolute paths, "..", links outside it) are refused.
#include "files.h"
#include <archive.h>
#include <archive_entry.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <stdlib.h>
#include <unistd.h>

static const char *const archive_types[] = {
    "application/zip", "application/x-tar", "application/x-compressed-tar", "application/x-bzip-compressed-tar",
    "application/x-xz-compressed-tar", "application/x-zstd-compressed-tar", "application/x-7z-compressed",
    "application/vnd.rar", "application/x-rar", "application/x-rar-compressed", "application/gzip",
    "application/x-gzip", "application/x-bzip", "application/x-bzip2", "application/x-xz", "application/zstd",
    "application/x-lzma-compressed-tar", "application/x-lz4-compressed-tar", "application/x-cpio",
    "application/vnd.debian.binary-package", "application/x-iso9660-image", "application/x-archive",
    "application/x-cd-image", "application/x-lzip-compressed-tar", "application/x-tarz", "application/java-archive",
    NULL};

gboolean archive_is_archive(GFileInfo *info, GFile *file) {
    (void)file;
    if (!info || g_file_info_get_file_type(info) != G_FILE_TYPE_REGULAR) return FALSE;
    const char *type = g_file_info_get_attribute_string(info, G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE);
    if (!type) type = g_file_info_get_attribute_string(info, G_FILE_ATTRIBUTE_STANDARD_FAST_CONTENT_TYPE);
    for (int i = 0; type && archive_types[i]; i++)
        if (g_content_type_is_a(type, archive_types[i])) return TRUE;
    return FALSE;
}

static void set_error(GError **error, struct archive *a, const char *fallback) {
    const char *msg = a ? archive_error_string(a) : NULL;
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "%s", msg ? msg : fallback);
}

static struct archive *open_read(const char *path, gboolean raw, GError **error) {
    struct archive *a = archive_read_new();
    archive_read_support_filter_all(a);
    if (raw) {
        archive_read_support_format_raw(a);
    } else {
        archive_read_support_format_all(a);
    }
    if (archive_read_open_filename(a, path, 64 * 1024) != ARCHIVE_OK) {
        set_error(error, a, "The archive could not be opened.");
        archive_read_free(a);
        return NULL;
    }
    return a;
}

static char *strip_ext(const char *name) {
    static const char *const exts[] = {".tar.gz", ".tar.bz2", ".tar.xz", ".tar.zst", ".tar.lz", ".tar.lz4", ".tgz",
                                       ".tbz2", ".txz", ".tar", ".zip", ".7z", ".rar", ".gz", ".bz2", ".xz", ".zst",
                                       ".cpio", ".deb", ".iso", ".jar", NULL};
    for (int i = 0; exts[i]; i++)
        if (g_str_has_suffix(name, exts[i]) && strlen(name) > strlen(exts[i]))
            return g_strndup(name, strlen(name) - strlen(exts[i]));
    return g_strdup(name);
}

static gboolean safe_path(const char *p) {
    if (!p || !*p || p[0] == '/') return FALSE;
    g_auto(GStrv) parts = g_strsplit(p, "/", -1);
    for (char **s = parts; *s; s++)
        if (g_str_equal(*s, "..")) return FALSE;
    return TRUE;
}

static char *top_component(const char *p) {
    while (g_str_has_prefix(p, "./")) p += 2;
    const char *slash = strchr(p, '/');
    return slash ? g_strndup(p, (gsize)(slash - p)) : g_strdup(p);
}

gboolean archive_extract(GFile *archive, GFile *dest_dir, GFile **out_root, GCancellable *cancel,
                         void (*progress)(gint64, gint64, gpointer), gpointer pdata, GError **error) {
    g_autofree char *path = g_file_get_path(archive);
    g_autofree char *dest = g_file_get_path(dest_dir);
    if (!path || !dest) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "Archives can be extracted in local folders only.");
        return FALSE;
    }
    struct stat st;
    gint64 total = stat(path, &st) == 0 ? st.st_size : 0;
    /* Pass 1: which top-level names does it have? */
    gboolean raw = FALSE;
    struct archive *a = open_read(path, FALSE, NULL);
    struct archive_entry *e;
    GHashTable *tops = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    gboolean top_is_dir = FALSE;
    int r = a ? archive_read_next_header(a, &e) : ARCHIVE_FATAL;
    if (r != ARCHIVE_OK) {
        /* A single compressed file (photo.jpg.gz) has no archive format: read it raw. */
        if (a) archive_read_free(a);
        a = open_read(path, TRUE, error);
        if (!a) {
            g_hash_table_unref(tops);
            return FALSE;
        }
        raw = TRUE;
        r = archive_read_next_header(a, &e);
        if (r != ARCHIVE_OK) {
            set_error(error, a, "This is not an archive that can be extracted.");
            archive_read_free(a);
            g_hash_table_unref(tops);
            return FALSE;
        }
    }
    g_autofree char *base = g_file_get_basename(archive);
    g_autofree char *stem = strip_ext(base);
    if (raw) {
        g_hash_table_add(tops, g_strdup(stem));
    } else {
        do {
            const char *p = archive_entry_pathname(e);
            if (!p) continue;
            while (g_str_has_prefix(p, "./")) p += 2;
            if (!*p) continue;
            char *top = top_component(p);
            if (strchr(p, '/') && strlen(p) > strlen(top) + 1) top_is_dir = TRUE;
            if (archive_entry_filetype(e) == AE_IFDIR) top_is_dir = top_is_dir || !strchr(p, '/') ||
                                                                     strlen(p) == strlen(top) + 1;
            g_hash_table_add(tops, top);
            if (g_cancellable_is_cancelled(cancel)) break;
        } while (archive_read_next_header(a, &e) == ARCHIVE_OK);
    }
    archive_read_free(a);
    if (g_cancellable_set_error_if_cancelled(cancel, error)) {
        g_hash_table_unref(tops);
        return FALSE;
    }
    /* Where it goes: one item extracts as itself, several into a folder named after the archive. */
    g_autoptr(GFile) root = NULL;
    g_autofree char *prefix_from = NULL; /* top-level name inside the archive */
    g_autofree char *prefix_to = NULL;   /* the name it gets on disk */
    if (g_hash_table_size(tops) == 1) {
        GList *keys = g_hash_table_get_keys(tops);
        prefix_from = g_strdup(keys->data);
        g_list_free(keys);
        root = ops_unique_name(dest_dir, prefix_from, top_is_dir);
        prefix_to = g_file_get_basename(root);
    } else {
        root = ops_unique_name(dest_dir, stem, TRUE);
        if (!g_file_make_directory(root, cancel, error)) {
            g_hash_table_unref(tops);
            return FALSE;
        }
    }
    g_hash_table_unref(tops);
    if (out_root) *out_root = g_object_ref(root);
    /* Real paths: the secure-symlinks check would refuse a home folder reached through a link. */
    g_autofree char *root_name = g_file_get_basename(root);
    g_autofree char *dest_parent = g_file_get_path(dest_dir);
    char *real = realpath(dest_parent, NULL);
    g_autofree char *parent_path = g_strdup(real ? real : dest_parent);
    free(real);
    g_autofree char *root_path = g_build_filename(parent_path, root_name, NULL);
    /* Pass 2: extract. */
    a = open_read(path, raw, error);
    if (!a) return FALSE;
    struct archive *w = archive_write_disk_new();
    archive_write_disk_set_options(w, ARCHIVE_EXTRACT_TIME | ARCHIVE_EXTRACT_PERM | ARCHIVE_EXTRACT_SECURE_SYMLINKS |
                                          ARCHIVE_EXTRACT_SECURE_NODOTDOT /* input paths were checked */ |
                                          ARCHIVE_EXTRACT_NO_OVERWRITE);
    archive_write_disk_set_standard_lookup(w);
    gboolean ok = TRUE;
    while (ok && (r = archive_read_next_header(a, &e)) == ARCHIVE_OK) {
        if (g_cancellable_set_error_if_cancelled(cancel, error)) {
            ok = FALSE;
            break;
        }
        const char *p = raw ? stem : archive_entry_pathname(e);
        while (p && g_str_has_prefix(p, "./")) p += 2;
        if (!p || !*p) continue;
        if (!safe_path(p)) continue;
        g_autofree char *target = NULL;
        if (prefix_from) {
            const char *rest = p + strlen(prefix_from);
            target = g_strconcat(parent_path, "/", prefix_to, rest, NULL);
        } else {
            target = g_strconcat(root_path, "/", p, NULL);
        }
        archive_entry_set_pathname(e, target);
        if (raw) archive_entry_set_perm(e, 0644), archive_entry_set_filetype(e, AE_IFREG);
        const char *hl = archive_entry_hardlink(e);
        if (hl) {
            while (g_str_has_prefix(hl, "./")) hl += 2;
            if (!safe_path(hl)) continue;
            g_autofree char *hlt = prefix_from ? g_strconcat(parent_path, "/", prefix_to, hl + strlen(prefix_from), NULL)
                                               : g_strconcat(root_path, "/", hl, NULL);
            archive_entry_set_hardlink(e, hlt);
        }
        if (archive_write_header(w, e) != ARCHIVE_OK) {
            if (archive_errno(w) == EEXIST) continue;
            set_error(error, w, "A file could not be written.");
            ok = FALSE;
            break;
        }
        const void *buf;
        size_t size;
        la_int64_t offset;
        int rr;
        while ((rr = archive_read_data_block(a, &buf, &size, &offset)) == ARCHIVE_OK) {
            if (archive_write_data_block(w, buf, size, offset) != ARCHIVE_OK) {
                set_error(error, w, "A file could not be written.");
                ok = FALSE;
                break;
            }
            if (progress) progress(archive_filter_bytes(a, -1), total, pdata);
            if (g_cancellable_is_cancelled(cancel)) break;
        }
        if (ok && rr != ARCHIVE_EOF && rr != ARCHIVE_OK && !g_cancellable_is_cancelled(cancel)) {
            const char *msg = archive_error_string(a);
            if (msg && (strstr(msg, "assphrase") || strstr(msg, "ncrypt")))
                g_set_error(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                            "This archive is protected by a password, which Stillo Files cannot open yet.");
            else
                set_error(error, a, "The archive is damaged.");
            ok = FALSE;
        }
        archive_write_finish_entry(w);
    }
    if (ok && r != ARCHIVE_EOF && !g_cancellable_is_cancelled(cancel)) {
        set_error(error, a, "The archive is damaged.");
        ok = FALSE;
    }
    if (ok && g_cancellable_set_error_if_cancelled(cancel, error)) ok = FALSE;
    archive_write_close(w);
    archive_write_free(w);
    archive_read_free(a);
    if (progress && ok) progress(total, total, pdata);
    return ok;
}

/* ---- compress ---- */
typedef struct {
    struct archive *a;
    GCancellable *cancel;
    gint64 done, total;
    void (*progress)(gint64, gint64, gpointer);
    gpointer pdata;
    GError **error;
} Writer;

static void total_size(const char *path, gint64 *total) {
    struct stat st;
    if (lstat(path, &st) != 0) return;
    if (!S_ISDIR(st.st_mode)) {
        if (S_ISREG(st.st_mode)) *total += st.st_size;
        return;
    }
    g_autoptr(GDir) d = g_dir_open(path, 0, NULL);
    const char *n;
    while (d && (n = g_dir_read_name(d))) {
        g_autofree char *c = g_build_filename(path, n, NULL);
        total_size(c, total);
    }
}

static gboolean add_path(Writer *wr, const char *path, const char *name) {
    if (g_cancellable_set_error_if_cancelled(wr->cancel, wr->error)) return FALSE;
    struct stat st;
    if (lstat(path, &st) != 0) return TRUE;
    struct archive_entry *e = archive_entry_new();
    archive_entry_copy_stat(e, &st);
    archive_entry_set_pathname(e, name);
    if (S_ISLNK(st.st_mode)) {
        char target[4096];
        ssize_t n = readlink(path, target, sizeof target - 1);
        if (n >= 0) {
            target[n] = 0;
            archive_entry_set_symlink(e, target);
        }
    }
    if (archive_write_header(wr->a, e) != ARCHIVE_OK) {
        set_error(wr->error, wr->a, "The archive could not be written.");
        archive_entry_free(e);
        return FALSE;
    }
    archive_entry_free(e);
    if (S_ISREG(st.st_mode)) {
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            char buf[64 * 1024];
            ssize_t n;
            while ((n = read(fd, buf, sizeof buf)) > 0) {
                if (archive_write_data(wr->a, buf, (size_t)n) < 0) {
                    set_error(wr->error, wr->a, "The archive could not be written.");
                    close(fd);
                    return FALSE;
                }
                wr->done += n;
                if (wr->progress) wr->progress(wr->done, wr->total, wr->pdata);
                if (g_cancellable_set_error_if_cancelled(wr->cancel, wr->error)) {
                    close(fd);
                    return FALSE;
                }
            }
            close(fd);
        }
    } else if (S_ISDIR(st.st_mode)) {
        g_autoptr(GDir) d = g_dir_open(path, 0, NULL);
        const char *n;
        GPtrArray *names = g_ptr_array_new_with_free_func(g_free);
        while (d && (n = g_dir_read_name(d))) g_ptr_array_add(names, g_strdup(n));
        for (guint i = 0; i < names->len; i++) {
            g_autofree char *c = g_build_filename(path, names->pdata[i], NULL);
            g_autofree char *cn = g_strconcat(name, "/", names->pdata[i], NULL);
            if (!add_path(wr, c, cn)) {
                g_ptr_array_unref(names);
                return FALSE;
            }
        }
        g_ptr_array_unref(names);
    }
    return TRUE;
}

gboolean archive_create(GList *files, GFile *archive, const char *format, GCancellable *cancel,
                        void (*progress)(gint64, gint64, gpointer), gpointer pdata, GError **error) {
    g_autofree char *out = g_file_get_path(archive);
    if (!out) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "Archives can be created in local folders only.");
        return FALSE;
    }
    Writer wr = {.cancel = cancel, .progress = progress, .pdata = pdata, .error = error};
    for (GList *l = files; l; l = l->next) {
        g_autofree char *p = g_file_get_path(l->data);
        if (!p) {
            g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "Only local files can be compressed.");
            return FALSE;
        }
        total_size(p, &wr.total);
    }
    wr.a = archive_write_new();
    if (g_strcmp0(format, "7z") == 0) {
        archive_write_set_format_7zip(wr.a);
    } else if (g_str_has_prefix(format ? format : "zip", "tar")) {
        archive_write_set_format_pax_restricted(wr.a);
        if (g_str_equal(format, "tar.xz")) archive_write_add_filter_xz(wr.a);
        else if (g_str_equal(format, "tar.gz")) archive_write_add_filter_gzip(wr.a);
        else if (g_str_equal(format, "tar.zst")) archive_write_add_filter_zstd(wr.a);
    } else {
        archive_write_set_format_zip(wr.a);
    }
    if (archive_write_open_filename(wr.a, out) != ARCHIVE_OK) {
        set_error(error, wr.a, "The archive could not be created.");
        archive_write_free(wr.a);
        return FALSE;
    }
    gboolean ok = TRUE;
    for (GList *l = files; l && ok; l = l->next) {
        g_autofree char *p = g_file_get_path(l->data);
        g_autofree char *name = g_path_get_basename(p);
        ok = add_path(&wr, p, name);
    }
    if (archive_write_close(wr.a) != ARCHIVE_OK && ok) {
        set_error(error, wr.a, "The archive could not be finished.");
        ok = FALSE;
    }
    archive_write_free(wr.a);
    return ok;
}
