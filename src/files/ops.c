// File operations: copy, move, link, trash, delete, restore, empty trash, compress and extract run on worker
// threads with progress in the title bar; rename and new folder are quick and run here. Each finished operation
// can be undone (and the undo redone): moves are moved back, trashed files are restored, created files go to
// the trash.
#include "files.h"
#include <string.h>
#include <unistd.h>

typedef enum { UNDO_MOVED, UNDO_TRASHED, UNDO_CREATED } UndoKind;

typedef struct {
    UndoKind kind;
    GList *a, *b; /* MOVED: from, to. TRASHED: original locations. CREATED: created files. */
    char *label;
} Undo;

typedef struct Job {
    OpKind kind;
    GList *sources, *targets; /* targets: explicit destination files, or NULL to use dest_dir */
    GFile *dest_dir;
    char *format;
    GtkWindow *parent;
    GCancellable *cancel;
    GMutex lock;
    char *title, *detail;
    gint64 total_bytes, done_bytes, file_base;
    int total_files, done_files;
    gint64 started;
    gboolean finished;
    int all_answer; /* conflict answer that applies to all, or 0 */
    gboolean skip_errors;
    GList *created, *moved_from, *moved_to, *trashed;
    GError *error;
    OpDoneFn done;
    gpointer data;
    gboolean is_undo, is_redo;
    char *label;
} Job;

enum { ANSWER_CANCEL = 1, ANSWER_SKIP, ANSWER_KEEP_BOTH, ANSWER_REPLACE, ANSWER_RETRY };

static GPtrArray *jobs;
static GList *buttons;
static GQueue undo_stack, redo_stack;
static guint tick_id;

static void undo_free(Undo *u) {
    g_list_free_full(u->a, g_object_unref);
    g_list_free_full(u->b, g_object_unref);
    g_free(u->label);
    g_free(u);
}

static void redo_clear(void) {
    Undo *u;
    while ((u = g_queue_pop_head(&redo_stack))) undo_free(u);
}

static void push_undo(UndoKind kind, GList *a, GList *b, const char *label, gboolean from_undo, gboolean from_redo) {
    if (!a) return;
    Undo *u = g_new0(Undo, 1);
    u->kind = kind;
    u->a = g_list_copy_deep(a, ref_copy, NULL);
    u->b = g_list_copy_deep(b, ref_copy, NULL);
    u->label = g_strdup(label);
    if (from_undo) {
        g_queue_push_head(&redo_stack, u);
    } else {
        if (!from_redo) redo_clear();
        g_queue_push_head(&undo_stack, u);
        while (g_queue_get_length(&undo_stack) > 50) undo_free(g_queue_pop_tail(&undo_stack));
    }
    files_window_reload_all();
}

gboolean ops_can_undo(void) { return !g_queue_is_empty(&undo_stack); }
gboolean ops_can_redo(void) { return !g_queue_is_empty(&redo_stack); }
const char *ops_undo_label(void) { Undo *u = g_queue_peek_head(&undo_stack); return u ? u->label : NULL; }
const char *ops_redo_label(void) { Undo *u = g_queue_peek_head(&redo_stack); return u ? u->label : NULL; }

void ops_show_error(GtkWindow *parent, const char *title, const GError *error) {
    GtkWidget *d = gtk_message_dialog_new(parent, GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
                                          GTK_MESSAGE_ERROR, GTK_BUTTONS_CLOSE, "%s", title);
    if (error) gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(d), "%s", error->message);
    g_signal_connect(d, "response", G_CALLBACK(gtk_widget_destroy), NULL);
    gtk_widget_show(d);
}

/* ---- names ---- */
static void split_ext(const char *name, gboolean is_dir, char **base, const char **ext) {
    const char *dot = NULL;
    if (!is_dir) {
        static const char *const doubles[] = {".tar.gz", ".tar.bz2", ".tar.xz", ".tar.zst", ".tar.lz", NULL};
        for (int i = 0; doubles[i] && !dot; i++)
            if (g_str_has_suffix(name, doubles[i]) && strlen(name) > strlen(doubles[i]))
                dot = name + strlen(name) - strlen(doubles[i]);
        if (!dot) {
            dot = strrchr(name, '.');
            if (dot == name) dot = NULL;
        }
    }
    *base = dot ? g_strndup(name, (gsize)(dot - name)) : g_strdup(name);
    *ext = dot ? dot : "";
}

static GFile *unique(GFile *dir, const char *name, gboolean is_dir, const char *word) {
    GFile *f = g_file_get_child(dir, name);
    if (!g_file_query_exists(f, NULL)) return f;
    g_object_unref(f);
    g_autofree char *base = NULL;
    const char *ext;
    split_ext(name, is_dir, &base, &ext);
    /* "photo (copy) (copy)" reads badly: strip an earlier suffix first. */
    char *paren = g_strrstr(base, " (");
    if (paren && g_str_has_suffix(base, ")")) *paren = 0;
    for (int i = word ? 1 : 2; i < 10000; i++) {
        g_autofree char *n = word ? (i == 1 ? g_strdup_printf("%s (%s)%s", base, word, ext)
                                            : g_strdup_printf("%s (%s %d)%s", base, word, i, ext))
                                  : g_strdup_printf("%s (%d)%s", base, i, ext);
        f = g_file_get_child(dir, n);
        if (!g_file_query_exists(f, NULL)) return f;
        g_object_unref(f);
    }
    return g_file_get_child(dir, name);
}

GFile *ops_unique_name(GFile *dir, const char *name, gboolean is_dir) { return unique(dir, name, is_dir, NULL); }

static char *display_name(GFile *file) {
    g_autoptr(GFileInfo) info = g_file_query_info(file, G_FILE_ATTRIBUTE_STANDARD_DISPLAY_NAME, 0, NULL, NULL);
    if (info) return g_strdup(g_file_info_get_display_name(info));
    char *base = g_file_get_basename(file);
    return base ? base : g_file_get_uri(file);
}

/* ---- asking from a worker thread ---- */
typedef struct {
    Job *job;
    GFile *source, *target;
    const GError *error;
    gboolean is_dir;
    int answer;
    gboolean all, done;
    GMutex m;
    GCond c;
} Ask;

static void ask_response(GtkDialog *d, int response, gpointer data) {
    Ask *a = data;
    GtkWidget *check = g_object_get_data(G_OBJECT(d), "all");
    g_mutex_lock(&a->m);
    a->answer = response > 0 ? response : ANSWER_CANCEL;
    a->all = check && gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(check));
    a->done = TRUE;
    g_cond_signal(&a->c);
    g_mutex_unlock(&a->m);
    gtk_widget_destroy(GTK_WIDGET(d));
}

static gboolean ask_main(gpointer data) {
    Ask *a = data;
    GtkWidget *d;
    if (a->error) {
        g_autofree char *name = a->source ? display_name(a->source) : g_strdup("");
        d = gtk_message_dialog_new(a->job->parent, GTK_DIALOG_DESTROY_WITH_PARENT, GTK_MESSAGE_ERROR, GTK_BUTTONS_NONE,
                                   "“%s” could not be %s", name,
                                   a->job->kind == OP_MOVE ? "moved" : a->job->kind == OP_TRASH ? "moved to the Trash"
                                   : a->job->kind == OP_DELETE || a->job->kind == OP_EMPTY_TRASH ? "deleted"
                                   : a->job->kind == OP_RESTORE ? "restored" : "copied");
        gboolean no_trash = a->job->kind == OP_TRASH && g_error_matches(a->error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED);
        gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(d), "%s",
                                                 no_trash ? "This location has no Trash. You can delete the item "
                                                            "permanently instead; it cannot be restored."
                                                          : a->error->message);
        gtk_dialog_add_buttons(GTK_DIALOG(d), "_Cancel", ANSWER_CANCEL, "_Skip", ANSWER_SKIP, "_Retry", ANSWER_RETRY,
                               NULL);
        if (a->job->kind == OP_TRASH && g_error_matches(a->error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED))
            gtk_dialog_add_button(GTK_DIALOG(d), "_Delete Permanently", ANSWER_REPLACE);
        gtk_dialog_set_default_response(GTK_DIALOG(d), ANSWER_SKIP);
    } else {
        g_autofree char *name = display_name(a->target);
        g_autoptr(GFile) parent = g_file_get_parent(a->target);
        g_autofree char *where = parent ? display_name(parent) : g_strdup("");
        d = gtk_message_dialog_new(a->job->parent, GTK_DIALOG_DESTROY_WITH_PARENT, GTK_MESSAGE_QUESTION,
                                   GTK_BUTTONS_NONE, a->is_dir ? "Merge folder “%s”?" : "Replace “%s”?", name);
        gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(d),
            a->is_dir ? "A folder with the same name already exists in “%s”. Merging asks before replacing any "
                        "file in it."
                      : "A file with the same name already exists in “%s”. Replacing it overwrites its content.",
            where);
        gtk_dialog_add_buttons(GTK_DIALOG(d), "_Cancel", ANSWER_CANCEL, "_Skip", ANSWER_SKIP, "_Keep Both",
                               ANSWER_KEEP_BOTH, a->is_dir ? "_Merge" : "_Replace", ANSWER_REPLACE, NULL);
        gtk_dialog_set_default_response(GTK_DIALOG(d), ANSWER_KEEP_BOTH);
        GtkWidget *rb = gtk_dialog_get_widget_for_response(GTK_DIALOG(d), ANSWER_REPLACE);
        gtk_style_context_add_class(gtk_widget_get_style_context(rb), "destructive-action");
    }
    if (a->job->total_files > 1) {
        GtkWidget *all = gtk_check_button_new_with_mnemonic("_Apply this action to all files and folders");
        gtk_box_pack_start(GTK_BOX(gtk_message_dialog_get_message_area(GTK_MESSAGE_DIALOG(d))), all, FALSE, FALSE, 0);
        gtk_widget_show(all);
        g_object_set_data(G_OBJECT(d), "all", all);
    }
    gtk_window_set_title(GTK_WINDOW(d), "");
    g_signal_connect(d, "response", G_CALLBACK(ask_response), a);
    gtk_widget_show(d);
    return G_SOURCE_REMOVE;
}

static int ask(Job *job, GFile *source, GFile *target, gboolean is_dir, const GError *error) {
    if (!error && job->all_answer) return job->all_answer;
    if (error && job->skip_errors) return ANSWER_SKIP;
    Ask a = {.job = job, .source = source, .target = target, .is_dir = is_dir, .error = error};
    g_mutex_init(&a.m);
    g_cond_init(&a.c);
    g_main_context_invoke(NULL, ask_main, &a);
    g_mutex_lock(&a.m);
    while (!a.done) g_cond_wait(&a.c, &a.m);
    g_mutex_unlock(&a.m);
    g_mutex_clear(&a.m);
    g_cond_clear(&a.c);
    if (a.all && !error && a.answer != ANSWER_CANCEL) job->all_answer = a.answer;
    if (a.all && error && a.answer == ANSWER_SKIP) job->skip_errors = TRUE;
    if (a.answer == ANSWER_CANCEL) g_cancellable_cancel(job->cancel);
    return a.answer;
}

/* ---- worker helpers ---- */
static void set_detail(Job *job, const char *fmt, ...) G_GNUC_PRINTF(2, 3);
static void set_detail(Job *job, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char *s = g_strdup_vprintf(fmt, ap);
    va_end(ap);
    g_mutex_lock(&job->lock);
    g_free(job->detail);
    job->detail = s;
    g_mutex_unlock(&job->lock);
}

static void count(Job *job, GFile *file) {
    if (g_cancellable_is_cancelled(job->cancel)) return;
    g_autoptr(GFileInfo) info = g_file_query_info(file, "standard::type,standard::size",
                                                  G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, job->cancel, NULL);
    if (!info) return;
    job->total_files++;
    if (g_file_info_get_file_type(info) != G_FILE_TYPE_DIRECTORY) {
        job->total_bytes += g_file_info_get_size(info);
        return;
    }
    g_autoptr(GFileEnumerator) en = g_file_enumerate_children(file, "standard::name,standard::type,standard::size",
                                                              G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, job->cancel, NULL);
    GFileInfo *ci;
    while (en && (ci = g_file_enumerator_next_file(en, job->cancel, NULL))) {
        g_autoptr(GFile) child = g_file_enumerator_get_child(en, ci);
        if (g_file_info_get_file_type(ci) == G_FILE_TYPE_DIRECTORY) {
            count(job, child);
        } else {
            job->total_files++;
            job->total_bytes += g_file_info_get_size(ci);
        }
        g_object_unref(ci);
    }
}

static void progress_cb(goffset current, goffset total, gpointer data) {
    (void)total;
    Job *job = data;
    job->done_bytes = job->file_base + current;
}

static gboolean delete_recursive(Job *job, GFile *file, GError **error) {
    g_autoptr(GFileInfo) info = g_file_query_info(file, "standard::type", G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS,
                                                  job->cancel, NULL);
    if (info && g_file_info_get_file_type(info) == G_FILE_TYPE_DIRECTORY) {
        g_autoptr(GFileEnumerator) en = g_file_enumerate_children(file, "standard::name",
                                                                  G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, job->cancel,
                                                                  error);
        if (!en) return FALSE;
        GFileInfo *ci;
        while ((ci = g_file_enumerator_next_file(en, job->cancel, error))) {
            g_autoptr(GFile) child = g_file_enumerator_get_child(en, ci);
            g_object_unref(ci);
            if (!delete_recursive(job, child, error)) return FALSE;
        }
        if (error && *error) return FALSE;
    }
    job->done_files++;
    return g_file_delete(file, job->cancel, error);
}

/* Copies one file or folder. Returns FALSE only when the whole job stops. */
static gboolean copy_one(Job *job, GFile *src, GFile *dst, gboolean merging, GFile **result);

static gboolean copy_dir(Job *job, GFile *src, GFile *dst, gboolean merging) {
    g_autoptr(GError) error = NULL;
    for (;;) {
        g_clear_error(&error);
        if (g_file_make_directory(dst, job->cancel, &error)) break;
        if (merging && g_error_matches(error, G_IO_ERROR, G_IO_ERROR_EXISTS)) break;
        if (g_cancellable_is_cancelled(job->cancel)) return FALSE;
        int a = ask(job, src, dst, TRUE, error);
        if (a == ANSWER_RETRY) continue;
        return a == ANSWER_SKIP;
    }
    g_file_copy_attributes(src, dst, G_FILE_COPY_NOFOLLOW_SYMLINKS, job->cancel, NULL);
    g_autoptr(GFileEnumerator) en = g_file_enumerate_children(src, "standard::name,standard::type",
                                                              G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, job->cancel, &error);
    if (!en) return !g_cancellable_is_cancelled(job->cancel);
    GFileInfo *ci;
    while ((ci = g_file_enumerator_next_file(en, job->cancel, NULL))) {
        g_autoptr(GFile) child = g_file_enumerator_get_child(en, ci);
        g_autoptr(GFile) target = g_file_get_child(dst, g_file_info_get_name(ci));
        g_object_unref(ci);
        if (!copy_one(job, child, target, merging, NULL)) return FALSE;
    }
    return !g_cancellable_is_cancelled(job->cancel);
}

static gboolean copy_one(Job *job, GFile *src, GFile *dst, gboolean merging, GFile **result) {
    if (g_cancellable_is_cancelled(job->cancel)) return FALSE;
    g_autoptr(GFileInfo) info = g_file_query_info(src, "standard::type,standard::size,standard::display-name",
                                                  G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, job->cancel, NULL);
    gboolean is_dir = info && g_file_info_get_file_type(info) == G_FILE_TYPE_DIRECTORY;
    set_detail(job, "%s", info ? g_file_info_get_display_name(info) : "");
    g_autoptr(GFile) target = g_object_ref(dst);
    gboolean overwrite = FALSE, merge = merging;
    if (g_file_has_prefix(target, src) || g_file_equal(target, src)) {
        if (job->kind == OP_MOVE && g_file_equal(target, src)) return TRUE; /* moved onto itself: nothing to do */
        g_autoptr(GError) e = g_error_new(G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                                          "You cannot copy or move a folder into itself.");
        return ask(job, src, NULL, is_dir, e) != ANSWER_CANCEL;
    }
    g_autoptr(GFileInfo) existing = g_file_query_info(target, "standard::type", G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS,
                                                      job->cancel, NULL);
    if (existing && !(merging && is_dir && g_file_info_get_file_type(existing) == G_FILE_TYPE_DIRECTORY)) {
        gboolean both_dirs = is_dir && g_file_info_get_file_type(existing) == G_FILE_TYPE_DIRECTORY;
        int a = ask(job, src, target, both_dirs, NULL);
        if (a == ANSWER_CANCEL) return FALSE;
        if (a == ANSWER_SKIP) {
            job->done_files++;
            return TRUE;
        }
        if (a == ANSWER_KEEP_BOTH) {
            g_autoptr(GFile) parent = g_file_get_parent(target);
            g_autofree char *base = g_file_get_basename(target);
            g_object_unref(target);
            target = unique(parent, base, is_dir, NULL);
        } else if (both_dirs) {
            merge = TRUE;
        } else {
            overwrite = TRUE;
        }
    }
    for (;;) {
        g_autoptr(GError) error = NULL;
        gboolean ok;
        if (job->kind == OP_LINK) {
            g_autofree char *path = g_file_get_path(src);
            ok = g_file_make_symbolic_link(target, path ? path : "", job->cancel, &error);
        } else if (job->kind == OP_MOVE) {
            GFileCopyFlags fl = G_FILE_COPY_NOFOLLOW_SYMLINKS | G_FILE_COPY_ALL_METADATA | G_FILE_COPY_NO_FALLBACK_FOR_MOVE |
                                (overwrite ? G_FILE_COPY_OVERWRITE : 0);
            ok = !merge && g_file_move(src, target, fl, job->cancel, NULL, NULL, &error);
            if (!ok && !g_cancellable_is_cancelled(job->cancel) &&
                (merge || g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED) ||
                 g_error_matches(error, G_IO_ERROR, G_IO_ERROR_WOULD_RECURSE) ||
                 g_error_matches(error, G_IO_ERROR, G_IO_ERROR_WOULD_MERGE))) {
                /* Another file system: copy, then delete the original. */
                g_clear_error(&error);
                OpKind k = job->kind;
                job->kind = OP_COPY;
                gboolean go = is_dir ? copy_dir(job, src, target, merge)
                                     : (ok = g_file_copy(src, target,
                                                         G_FILE_COPY_NOFOLLOW_SYMLINKS | G_FILE_COPY_ALL_METADATA |
                                                             (overwrite ? G_FILE_COPY_OVERWRITE : 0),
                                                         job->cancel, progress_cb, job, &error));
                job->kind = k;
                if (is_dir) {
                    if (!go) return FALSE;
                    ok = delete_recursive(job, src, &error);
                } else if (ok) {
                    ok = g_file_delete(src, job->cancel, &error);
                }
            } else if (ok && is_dir) {
                job->done_files++;
            }
        } else if (is_dir) {
            if (!copy_dir(job, src, target, merge)) return FALSE;
            ok = TRUE;
        } else {
            ok = g_file_copy(src, target,
                             G_FILE_COPY_NOFOLLOW_SYMLINKS | G_FILE_COPY_ALL_METADATA |
                                 (overwrite ? G_FILE_COPY_OVERWRITE : 0),
                             job->cancel, progress_cb, job, &error);
        }
        if (ok) {
            if (!is_dir) {
                job->done_files++;
                job->file_base += info ? g_file_info_get_size(info) : 0;
                job->done_bytes = job->file_base;
            }
            if (result) *result = g_object_ref(target);
            return TRUE;
        }
        if (g_cancellable_is_cancelled(job->cancel)) return FALSE;
        int a = ask(job, src, target, is_dir, error);
        if (a == ANSWER_RETRY) continue;
        return a == ANSWER_SKIP;
    }
}

/* ---- the operations ---- */
static void run_copy(Job *job) {
    for (GList *l = job->sources; l; l = l->next) count(job, l->data);
    GList *t = job->targets;
    for (GList *l = job->sources; l && !g_cancellable_is_cancelled(job->cancel); l = l->next) {
        GFile *src = l->data;
        g_autoptr(GFile) dst = NULL;
        if (t) {
            dst = g_object_ref(t->data);
            t = t->next;
        } else {
            g_autofree char *base = g_file_get_basename(src);
            g_autoptr(GFile) parent = g_file_get_parent(src);
            gboolean same = parent && g_file_equal(parent, job->dest_dir);
            if (same && job->kind == OP_MOVE) continue;
            g_autoptr(GFileInfo) info = g_file_query_info(src, "standard::type", G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS,
                                                          NULL, NULL);
            gboolean is_dir = info && g_file_info_get_file_type(info) == G_FILE_TYPE_DIRECTORY;
            if (job->kind == OP_DUPLICATE || (same && job->kind == OP_COPY))
                dst = unique(job->dest_dir, base, is_dir, "copy");
            else if (same && job->kind == OP_LINK)
                dst = unique(job->dest_dir, base, is_dir, "link");
            else
                dst = g_file_get_child(job->dest_dir, base);
        }
        OpKind k = job->kind;
        if (k == OP_DUPLICATE) job->kind = OP_COPY;
        GFile *made = NULL;
        gboolean go = copy_one(job, src, dst, FALSE, &made);
        job->kind = k;
        if (made) {
            job->created = g_list_append(job->created, made);
            if (k == OP_MOVE) {
                job->moved_from = g_list_append(job->moved_from, g_object_ref(src));
                job->moved_to = g_list_append(job->moved_to, g_object_ref(made));
            }
        }
        if (!go) break;
    }
}

static void run_trash(Job *job) {
    job->total_files = (int)g_list_length(job->sources);
    for (GList *l = job->sources; l && !g_cancellable_is_cancelled(job->cancel); l = l->next) {
        g_autofree char *name = display_name(l->data);
        set_detail(job, "%s", name);
        for (;;) {
            g_autoptr(GError) error = NULL;
            if (g_file_trash(l->data, job->cancel, &error)) {
                job->trashed = g_list_append(job->trashed, g_object_ref(l->data));
                break;
            }
            if (g_cancellable_is_cancelled(job->cancel)) return;
            int a = ask(job, l->data, NULL, FALSE, error);
            if (a == ANSWER_RETRY) continue;
            if (a == ANSWER_REPLACE) { /* delete permanently */
                g_clear_error(&error);
                delete_recursive(job, l->data, &error);
            }
            if (a == ANSWER_CANCEL) return;
            break;
        }
        job->done_files++;
    }
}

static void run_delete(Job *job) {
    for (GList *l = job->sources; l; l = l->next) count(job, l->data);
    for (GList *l = job->sources; l && !g_cancellable_is_cancelled(job->cancel); l = l->next) {
        g_autofree char *name = display_name(l->data);
        set_detail(job, "%s", name);
        for (;;) {
            g_autoptr(GError) error = NULL;
            if (delete_recursive(job, l->data, &error)) break;
            if (g_cancellable_is_cancelled(job->cancel)) return;
            int a = ask(job, l->data, NULL, FALSE, error);
            if (a == ANSWER_RETRY) continue;
            if (a == ANSWER_CANCEL) return;
            break;
        }
    }
}

/* Restores trash:/// items to where they came from, or (undo) the trashed files at these original paths. */
static void run_restore(Job *job, gboolean by_original) {
    GList *items = NULL, *origs = NULL;
    if (by_original) {
        g_autoptr(GFile) trash = g_file_new_for_uri("trash:///");
        g_autoptr(GFileEnumerator) en = g_file_enumerate_children(trash, "standard::name,trash::orig-path,trash::deletion-date",
                                                                  0, job->cancel, NULL);
        GHashTable *best = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
        GFileInfo *ci;
        while (en && (ci = g_file_enumerator_next_file(en, job->cancel, NULL))) {
            const char *orig = g_file_info_get_attribute_byte_string(ci, G_FILE_ATTRIBUTE_TRASH_ORIG_PATH);
            if (orig) {
                GFileInfo *old = g_hash_table_lookup(best, orig);
                const char *dold = old ? g_file_info_get_attribute_string(old, G_FILE_ATTRIBUTE_TRASH_DELETION_DATE) : NULL;
                const char *dnew = g_file_info_get_attribute_string(ci, G_FILE_ATTRIBUTE_TRASH_DELETION_DATE);
                if (!old || g_strcmp0(dnew, dold) > 0) {
                    g_object_set_data_full(G_OBJECT(ci), "child", g_file_enumerator_get_child(en, ci), g_object_unref);
                    g_hash_table_insert(best, g_strdup(orig), g_object_ref(ci));
                }
            }
            g_object_unref(ci);
        }
        for (GList *l = job->sources; l; l = l->next) {
            g_autofree char *path = g_file_get_path(l->data);
            GFileInfo *hit = path ? g_hash_table_lookup(best, path) : NULL;
            if (!hit) continue;
            items = g_list_append(items, g_object_ref(g_object_get_data(G_OBJECT(hit), "child")));
            origs = g_list_append(origs, g_object_ref(l->data));
        }
        g_hash_table_unref(best);
    } else {
        for (GList *l = job->sources; l; l = l->next) {
            g_autoptr(GFileInfo) info = g_file_query_info(l->data, G_FILE_ATTRIBUTE_TRASH_ORIG_PATH, 0, job->cancel, NULL);
            const char *orig = info ? g_file_info_get_attribute_byte_string(info, G_FILE_ATTRIBUTE_TRASH_ORIG_PATH) : NULL;
            if (!orig) continue;
            items = g_list_append(items, g_object_ref(l->data));
            origs = g_list_append(origs, g_file_new_for_path(orig));
        }
    }
    OpKind k = job->kind;
    job->kind = OP_MOVE;
    job->total_files = (int)g_list_length(items);
    for (GList *a = items, *b = origs; a && b && !g_cancellable_is_cancelled(job->cancel); a = a->next, b = b->next) {
        g_autoptr(GFile) parent = g_file_get_parent(b->data);
        if (parent) g_file_make_directory_with_parents(parent, NULL, NULL);
        GFile *made = NULL;
        gboolean go = copy_one(job, a->data, b->data, FALSE, &made);
        if (made) job->created = g_list_append(job->created, made);
        if (!go) break;
    }
    job->kind = k;
    g_list_free_full(items, g_object_unref);
    g_list_free_full(origs, g_object_unref);
}

static void run_empty_trash(Job *job) {
    g_autoptr(GFile) trash = g_file_new_for_uri("trash:///");
    g_autoptr(GFileEnumerator) en = g_file_enumerate_children(trash, "standard::name", 0, job->cancel, NULL);
    GFileInfo *ci;
    GList *children = NULL;
    while (en && (ci = g_file_enumerator_next_file(en, job->cancel, NULL))) {
        children = g_list_prepend(children, g_file_enumerator_get_child(en, ci));
        g_object_unref(ci);
    }
    job->total_files = (int)g_list_length(children);
    for (GList *l = children; l && !g_cancellable_is_cancelled(job->cancel); l = l->next) {
        g_autoptr(GError) error = NULL;
        /* The trash backend deletes a whole folder at once. */
        if (!g_file_delete(l->data, job->cancel, &error)) delete_recursive(job, l->data, NULL);
        job->done_files++;
    }
    g_list_free_full(children, g_object_unref);
}

static void archive_progress(gint64 done, gint64 total, gpointer data) {
    Job *job = data;
    job->done_bytes = done;
    job->total_bytes = total;
}

static void run_compress(Job *job) {
    for (GList *l = job->sources; l; l = l->next) count(job, l->data);
    GFile *archive = job->targets->data;
    g_autofree char *name = display_name(archive);
    set_detail(job, "%s", name);
    g_autoptr(GError) error = NULL;
    if (archive_create(job->sources, archive, job->format, job->cancel, archive_progress, job, &error)) {
        job->created = g_list_append(job->created, g_object_ref(archive));
    } else {
        g_file_delete(archive, NULL, NULL);
        if (!g_cancellable_is_cancelled(job->cancel)) job->error = g_steal_pointer(&error);
    }
}

static void run_extract(Job *job) {
    for (GList *l = job->sources; l && !g_cancellable_is_cancelled(job->cancel); l = l->next) {
        g_autofree char *name = display_name(l->data);
        set_detail(job, "%s", name);
        g_autoptr(GError) error = NULL;
        GFile *root = NULL;
        if (archive_extract(l->data, job->dest_dir, &root, job->cancel, archive_progress, job, &error)) {
            if (root) job->created = g_list_append(job->created, root);
        } else if (!g_cancellable_is_cancelled(job->cancel)) {
            if (root) {
                delete_recursive(job, root, NULL);
                g_object_unref(root);
            }
            job->error = g_steal_pointer(&error);
            break;
        }
    }
}

static gpointer worker(gpointer data) {
    Job *job = data;
    switch (job->kind) {
    case OP_COPY: case OP_MOVE: case OP_LINK: case OP_DUPLICATE: run_copy(job); break;
    case OP_TRASH: run_trash(job); break;
    case OP_DELETE: run_delete(job); break;
    case OP_RESTORE: run_restore(job, job->dest_dir != NULL); break;
    case OP_EMPTY_TRASH: run_empty_trash(job); break;
    case OP_COMPRESS: run_compress(job); break;
    case OP_EXTRACT: run_extract(job); break;
    default: break;
    }
    return NULL;
}

/* ---- the title bar button ---- */
typedef struct {
    GtkWidget *button, *pie, *list, *popover;
} OpsButton;

static void job_cancel_clicked(GtkButton *b, gpointer data) {
    (void)b;
    Job *job = data;
    if (jobs && g_ptr_array_find(jobs, job, NULL)) g_cancellable_cancel(job->cancel);
}

static void job_fraction(Job *job, double *fraction, char **text) {
    if (job->total_bytes > 0) {
        *fraction = CLAMP((double)job->done_bytes / (double)job->total_bytes, 0, 1);
        g_autofree char *d = g_format_size((guint64)job->done_bytes), *t = g_format_size((guint64)job->total_bytes);
        double secs = (double)(g_get_monotonic_time() - job->started) / G_USEC_PER_SEC;
        if (secs > 2 && job->done_bytes > 0 && *fraction < 1) {
            double left = secs * (1 - *fraction) / *fraction;
            *text = left > 90 ? g_strdup_printf("%s of %s, about %d minutes left", d, t, (int)(left / 60 + 0.5))
                              : g_strdup_printf("%s of %s, %d seconds left", d, t, MAX(1, (int)left));
        } else {
            *text = g_strdup_printf("%s of %s", d, t);
        }
    } else if (job->total_files > 0) {
        *fraction = CLAMP((double)job->done_files / job->total_files, 0, 1);
        *text = g_strdup_printf("%d of %d", MIN(job->done_files, job->total_files), job->total_files);
    } else {
        *fraction = 0;
        *text = g_strdup("Preparing…");
    }
}

static void rebuild_list(OpsButton *ob) {
    GList *children = gtk_container_get_children(GTK_CONTAINER(ob->list));
    for (GList *l = children; l; l = l->next) gtk_widget_destroy(l->data);
    g_list_free(children);
    for (guint i = 0; jobs && i < jobs->len; i++) {
        Job *job = jobs->pdata[i];
        GtkWidget *row = gtk_grid_new();
        gtk_style_context_add_class(gtk_widget_get_style_context(row), "op-row");
        gtk_grid_set_column_spacing(GTK_GRID(row), 10);
        gtk_grid_set_row_spacing(GTK_GRID(row), 4);
        GtkWidget *title = gtk_label_new(job->title);
        gtk_label_set_xalign(GTK_LABEL(title), 0);
        gtk_label_set_ellipsize(GTK_LABEL(title), PANGO_ELLIPSIZE_MIDDLE);
        gtk_label_set_max_width_chars(GTK_LABEL(title), 34);
        gtk_style_context_add_class(gtk_widget_get_style_context(title), "op-title");
        GtkWidget *bar = gtk_progress_bar_new();
        gtk_widget_set_hexpand(bar, TRUE);
        GtkWidget *detail = gtk_label_new("");
        gtk_label_set_xalign(GTK_LABEL(detail), 0);
        gtk_label_set_ellipsize(GTK_LABEL(detail), PANGO_ELLIPSIZE_MIDDLE);
        gtk_label_set_max_width_chars(GTK_LABEL(detail), 34);
        gtk_style_context_add_class(gtk_widget_get_style_context(detail), "dim-label");
        GtkWidget *cancel = gtk_button_new_from_icon_name("process-stop-symbolic", GTK_ICON_SIZE_BUTTON);
        gtk_widget_set_tooltip_text(cancel, "Stop");
        gtk_style_context_add_class(gtk_widget_get_style_context(cancel), "circular");
        gtk_widget_set_valign(cancel, GTK_ALIGN_CENTER);
        g_signal_connect(cancel, "clicked", G_CALLBACK(job_cancel_clicked), job);
        gtk_grid_attach(GTK_GRID(row), title, 0, 0, 1, 1);
        gtk_grid_attach(GTK_GRID(row), bar, 0, 1, 1, 1);
        gtk_grid_attach(GTK_GRID(row), detail, 0, 2, 1, 1);
        gtk_grid_attach(GTK_GRID(row), cancel, 1, 0, 1, 3);
        g_object_set_data(G_OBJECT(row), "job", job);
        g_object_set_data(G_OBJECT(row), "bar", bar);
        g_object_set_data(G_OBJECT(row), "detail", detail);
        gtk_container_add(GTK_CONTAINER(ob->list), row);
    }
    gtk_widget_show_all(ob->list);
}

static void update_buttons(void) {
    double total = 0;
    int n = jobs ? (int)jobs->len : 0;
    for (int i = 0; i < n; i++) {
        double f;
        g_autofree char *t = NULL;
        job_fraction(jobs->pdata[i], &f, &t);
        total += f;
    }
    for (GList *l = buttons; l; l = l->next) {
        OpsButton *ob = l->data;
        g_object_set_data(G_OBJECT(ob->pie), "fraction", GINT_TO_POINTER((int)(n ? total / n * 1000 : 1000)));
        gtk_widget_queue_draw(ob->pie);
        gtk_widget_set_visible(ob->button, n > 0);
        GList *rows = gtk_container_get_children(GTK_CONTAINER(ob->list));
        for (GList *r = rows; r; r = r->next) {
            Job *job = g_object_get_data(r->data, "job");
            double f;
            g_autofree char *t = NULL;
            job_fraction(job, &f, &t);
            gtk_progress_bar_set_fraction(g_object_get_data(r->data, "bar"), f);
            g_mutex_lock(&job->lock);
            g_autofree char *line = job->detail && *job->detail ? g_strdup_printf("%s — %s", t, job->detail)
                                                                : g_strdup(t);
            g_mutex_unlock(&job->lock);
            gtk_label_set_text(g_object_get_data(r->data, "detail"), line);
        }
        g_list_free(rows);
    }
}

static gboolean tick(gpointer data) {
    (void)data;
    update_buttons();
    if (jobs && jobs->len) return G_SOURCE_CONTINUE;
    tick_id = 0;
    return G_SOURCE_REMOVE;
}

static gboolean draw_pie(GtkWidget *w, cairo_t *cr, gpointer data) {
    (void)data;
    int width = gtk_widget_get_allocated_width(w), height = gtk_widget_get_allocated_height(w);
    double f = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(w), "fraction")) / 1000.0;
    GdkRGBA ink;
    gtk_style_context_get_color(gtk_widget_get_style_context(w), gtk_widget_get_state_flags(w), &ink);
    double r = MIN(width, height) / 2.0 - 1.5, cx = width / 2.0, cy = height / 2.0;
    cairo_set_line_width(cr, 2);
    cairo_set_source_rgba(cr, ink.red, ink.green, ink.blue, 0.25);
    cairo_arc(cr, cx, cy, r, 0, 2 * G_PI);
    cairo_stroke(cr);
    GdkRGBA accent = {0.0, 0.478, 1.0, 1};
    if (style_dark()) accent = (GdkRGBA){0.039, 0.518, 1.0, 1};
    gdk_cairo_set_source_rgba(cr, &accent);
    cairo_move_to(cr, cx, cy);
    cairo_arc(cr, cx, cy, r - 2.5, -G_PI / 2, -G_PI / 2 + 2 * G_PI * MAX(f, 0.04));
    cairo_close_path(cr);
    cairo_fill(cr);
    return TRUE;
}

static void button_destroyed(GtkWidget *w, gpointer data) {
    (void)w;
    buttons = g_list_remove(buttons, data);
    g_free(data);
}

GtkWidget *ops_button_new(void) {
    OpsButton *ob = g_new0(OpsButton, 1);
    ob->button = gtk_menu_button_new();
    gtk_widget_set_tooltip_text(ob->button, "File operations");
    gtk_style_context_add_class(gtk_widget_get_style_context(ob->button), "ops-button");
    ob->pie = gtk_drawing_area_new();
    gtk_widget_set_size_request(ob->pie, 18, 18);
    g_signal_connect(ob->pie, "draw", G_CALLBACK(draw_pie), NULL);
    gtk_container_add(GTK_CONTAINER(ob->button), ob->pie);
    ob->popover = gtk_popover_new(ob->button);
    ob->list = gtk_box_new(GTK_ORIENTATION_VERTICAL, 14);
    gtk_container_set_border_width(GTK_CONTAINER(ob->list), 14);
    gtk_widget_set_size_request(ob->list, 340, -1);
    gtk_container_add(GTK_CONTAINER(ob->popover), ob->list);
    gtk_menu_button_set_popover(GTK_MENU_BUTTON(ob->button), ob->popover);
    gtk_widget_set_no_show_all(ob->button, TRUE);
    gtk_widget_show(ob->pie);
    buttons = g_list_prepend(buttons, ob);
    g_signal_connect(ob->button, "destroy", G_CALLBACK(button_destroyed), ob);
    rebuild_list(ob);
    update_buttons();
    return ob->button;
}

/* ---- running jobs ---- */
static void job_free(Job *job) {
    g_list_free_full(job->sources, g_object_unref);
    g_list_free_full(job->targets, g_object_unref);
    g_list_free_full(job->created, g_object_unref);
    g_list_free_full(job->moved_from, g_object_unref);
    g_list_free_full(job->moved_to, g_object_unref);
    g_list_free_full(job->trashed, g_object_unref);
    g_clear_object(&job->dest_dir);
    g_clear_object(&job->cancel);
    g_clear_object(&job->parent);
    g_clear_error(&job->error);
    g_mutex_clear(&job->lock);
    g_free(job->title);
    g_free(job->detail);
    g_free(job->format);
    g_free(job->label);
    g_free(job);
}

static void job_finished(GObject *source, GAsyncResult *res, gpointer data) {
    (void)source;
    (void)res;
    Job *job = data;
    g_ptr_array_remove(jobs, job);
    for (GList *l = buttons; l; l = l->next) rebuild_list(l->data);
    update_buttons();
    gboolean u = job->is_undo, r = job->is_redo;
    if (job->kind == OP_MOVE || (job->kind == OP_RESTORE && !job->dest_dir && job->created)) {
        if (job->kind == OP_MOVE) push_undo(UNDO_MOVED, job->moved_from, job->moved_to, job->label, u, r);
        else push_undo(UNDO_CREATED, job->created, NULL, job->label, u, r);
    } else if (job->kind == OP_RESTORE) {
        push_undo(UNDO_CREATED, job->created, NULL, job->label, u, r);
    } else if (job->kind == OP_TRASH) {
        push_undo(UNDO_TRASHED, job->trashed, NULL, job->label, u, r);
    } else if (job->kind == OP_COPY || job->kind == OP_DUPLICATE || job->kind == OP_LINK ||
               job->kind == OP_COMPRESS || job->kind == OP_EXTRACT) {
        push_undo(UNDO_CREATED, job->created, NULL, job->label, u, r);
    }
    if (job->error) ops_show_error(job->parent, job->kind == OP_EXTRACT ? "The archive could not be extracted"
                                                : job->kind == OP_COMPRESS ? "The archive could not be created"
                                                : "The operation failed", job->error);
    dir_files_changed(job->sources);
    dir_files_changed(job->created);
    dir_files_changed(job->moved_to);
    if (job->targets) dir_files_changed(job->targets);
    if (job->done) job->done(job->created, job->data);
    files_window_reload_all();
    job_free(job);
}

static void job_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancel) {
    (void)task;
    (void)source;
    (void)cancel;
    worker(data);
}

static Job *job_new(OpKind kind, GtkWindow *parent, GList *sources) {
    Job *job = g_new0(Job, 1);
    job->kind = kind;
    job->parent = parent ? g_object_ref(parent) : NULL;
    job->sources = g_list_copy_deep(sources, ref_copy, NULL);
    job->cancel = g_cancellable_new();
    g_mutex_init(&job->lock);
    return job;
}

static void job_start(Job *job) {
    if (!jobs) jobs = g_ptr_array_new();
    job->started = g_get_monotonic_time();
    g_ptr_array_add(jobs, job);
    for (GList *l = buttons; l; l = l->next) rebuild_list(l->data);
    update_buttons();
    if (!tick_id) tick_id = g_timeout_add(150, tick, NULL);
    GTask *task = g_task_new(NULL, NULL, job_finished, job);
    g_task_set_task_data(task, job, NULL);
    g_task_run_in_thread(task, job_thread);
    g_object_unref(task);
}

static char *count_label(GList *files) {
    guint n = g_list_length(files);
    if (n == 1) {
        g_autofree char *name = display_name(files->data);
        return g_strdup_printf("“%s”", name);
    }
    return g_strdup_printf("%u items", n);
}

void ops_copy(GtkWindow *parent, GList *files, GFile *dest_dir, OpKind kind, OpDoneFn done, gpointer data) {
    if (!files || !dest_dir) return;
    Job *job = job_new(kind, parent, files);
    job->dest_dir = g_object_ref(dest_dir);
    job->done = done;
    job->data = data;
    g_autofree char *what = count_label(files);
    g_autofree char *where = display_name(dest_dir);
    const char *verb = kind == OP_MOVE ? "Moving" : kind == OP_LINK ? "Linking" : kind == OP_DUPLICATE ? "Duplicating"
                                                                                                       : "Copying";
    job->title = kind == OP_DUPLICATE ? g_strdup_printf("%s %s", verb, what)
                                      : g_strdup_printf("%s %s to “%s”", verb, what, where);
    job->label = g_strdup(kind == OP_MOVE ? "Move" : kind == OP_LINK ? "Make Link" : kind == OP_DUPLICATE ? "Duplicate"
                                                                                                         : "Copy");
    job_start(job);
}

void ops_trash(GtkWindow *parent, GList *files) {
    if (!files) return;
    Job *job = job_new(OP_TRASH, parent, files);
    g_autofree char *what = count_label(files);
    job->title = g_strdup_printf("Moving %s to the Trash", what);
    job->label = g_strdup("Move to Trash");
    job_start(job);
}

static void delete_response(GtkDialog *d, int response, gpointer data) {
    Job *job = data;
    gtk_widget_destroy(GTK_WIDGET(d));
    if (response == GTK_RESPONSE_ACCEPT) job_start(job);
    else job_free(job);
}

static void confirm(Job *job, const char *primary, const char *secondary, const char *action) {
    GtkWidget *d = gtk_message_dialog_new(job->parent, GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
                                          GTK_MESSAGE_WARNING, GTK_BUTTONS_NONE, "%s", primary);
    gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(d), "%s", secondary);
    gtk_dialog_add_buttons(GTK_DIALOG(d), "_Cancel", GTK_RESPONSE_CANCEL, action, GTK_RESPONSE_ACCEPT, NULL);
    gtk_style_context_add_class(gtk_widget_get_style_context(gtk_dialog_get_widget_for_response(GTK_DIALOG(d),
                                    GTK_RESPONSE_ACCEPT)), "destructive-action");
    gtk_dialog_set_default_response(GTK_DIALOG(d), GTK_RESPONSE_CANCEL);
    g_signal_connect(d, "response", G_CALLBACK(delete_response), job);
    gtk_widget_show(d);
}

void ops_delete(GtkWindow *parent, GList *files) {
    if (!files) return;
    Job *job = job_new(OP_DELETE, parent, files);
    g_autofree char *what = count_label(files);
    job->title = g_strdup_printf("Deleting %s", what);
    g_autofree char *q = g_list_length(files) == 1 ? g_strdup_printf("Delete %s permanently?", what)
                                                   : g_strdup_printf("Delete %s permanently?", what);
    confirm(job, q, "Deleted items are not sent to the Trash and cannot be brought back.", "_Delete");
}

void ops_restore(GtkWindow *parent, GList *trashed) {
    if (!trashed) return;
    Job *job = job_new(OP_RESTORE, parent, trashed);
    g_autofree char *what = count_label(trashed);
    job->title = g_strdup_printf("Restoring %s", what);
    job->label = g_strdup("Restore");
    job_start(job);
}

void ops_empty_trash(GtkWindow *parent) {
    Job *job = job_new(OP_EMPTY_TRASH, parent, NULL);
    job->title = g_strdup("Emptying the Trash");
    confirm(job, "Empty the Trash?", "All items in the Trash are deleted permanently.", "_Empty Trash");
}

gboolean ops_rename(GtkWindow *parent, GFile *file, const char *name, GFile **renamed) {
    g_autoptr(GError) error = NULL;
    GFile *out = g_file_set_display_name(file, name, NULL, &error);
    if (!out) {
        ops_show_error(parent, "The item could not be renamed", error);
        return FALSE;
    }
    starred_rename(file, out);
    GList *a = g_list_append(NULL, file), *b = g_list_append(NULL, out);
    dir_files_changed(a);
    dir_files_changed(b);
    push_undo(UNDO_MOVED, a, b, "Rename", FALSE, FALSE);
    g_list_free(a);
    g_list_free(b);
    if (renamed) *renamed = out;
    else g_object_unref(out);
    return TRUE;
}

void ops_batch_rename(GtkWindow *parent, GList *files, GList *names) {
    GList *from = NULL, *to = NULL;
    /* Two passes through temporary names, so "a"->"b" and "b"->"a" work. */
    GList *tmp = NULL;
    int i = 0;
    for (GList *f = files, *n = names; f && n; f = f->next, n = n->next, i++) {
        g_autofree char *base = g_file_get_basename(f->data);
        if (g_strcmp0(base, n->data) == 0) {
            tmp = g_list_append(tmp, NULL);
            continue;
        }
        g_autofree char *t = g_strdup_printf(".stillo-rename-%d-%d", (int)getpid(), i);
        g_autoptr(GError) error = NULL;
        GFile *moved = g_file_set_display_name(f->data, t, NULL, &error);
        if (!moved) ops_show_error(parent, "An item could not be renamed", error);
        tmp = g_list_append(tmp, moved);
    }
    GList *t = tmp;
    for (GList *f = files, *n = names; f && n && t; f = f->next, n = n->next, t = t->next) {
        if (!t->data) continue;
        g_autoptr(GError) error = NULL;
        GFile *out = g_file_set_display_name(t->data, n->data, NULL, &error);
        if (!out) {
            ops_show_error(parent, "An item could not be renamed", error);
            g_autofree char *orig = g_file_get_basename(f->data);
            out = g_file_set_display_name(t->data, orig, NULL, NULL);
            if (out) g_object_unref(out);
            continue;
        }
        starred_rename(f->data, out);
        from = g_list_append(from, g_object_ref(f->data));
        to = g_list_append(to, out);
    }
    g_list_free_full(tmp, (GDestroyNotify)(void (*)(void))g_object_unref);
    dir_files_changed(from);
    dir_files_changed(to);
    push_undo(UNDO_MOVED, from, to, "Rename", FALSE, FALSE);
    g_list_free_full(from, g_object_unref);
    g_list_free_full(to, g_object_unref);
}

GFile *ops_mkdir(GtkWindow *parent, GFile *dir, const char *name) {
    g_autoptr(GFile) f = g_file_get_child_for_display_name(dir, name, NULL);
    g_autoptr(GError) error = NULL;
    if (!f || !g_file_make_directory(f, NULL, &error)) {
        ops_show_error(parent, "The folder could not be created", error);
        return NULL;
    }
    GList *a = g_list_append(NULL, f);
    dir_files_changed(a);
    push_undo(UNDO_CREATED, a, NULL, "New Folder", FALSE, FALSE);
    g_list_free(a);
    return g_steal_pointer(&f);
}

GFile *ops_mkfile(GtkWindow *parent, GFile *dir, const char *name, GFile *template_file) {
    g_autoptr(GFile) f = g_file_get_child_for_display_name(dir, name, NULL);
    g_autoptr(GError) error = NULL;
    gboolean ok = FALSE;
    if (f && template_file) {
        ok = g_file_copy(template_file, f, G_FILE_COPY_NONE, NULL, NULL, NULL, &error);
    } else if (f) {
        GFileOutputStream *out = g_file_create(f, G_FILE_CREATE_NONE, NULL, &error);
        ok = out != NULL;
        g_clear_object(&out);
    }
    if (!ok) {
        ops_show_error(parent, "The document could not be created", error);
        return NULL;
    }
    GList *a = g_list_append(NULL, f);
    dir_files_changed(a);
    push_undo(UNDO_CREATED, a, NULL, "New Document", FALSE, FALSE);
    g_list_free(a);
    return g_steal_pointer(&f);
}

void ops_compress(GtkWindow *parent, GList *files, GFile *archive, const char *format, OpDoneFn done, gpointer data) {
    Job *job = job_new(OP_COMPRESS, parent, files);
    job->targets = g_list_append(NULL, g_object_ref(archive));
    job->format = g_strdup(format);
    job->done = done;
    job->data = data;
    g_autofree char *name = display_name(archive);
    g_autofree char *base = g_file_get_basename(archive);
    job->title = g_strdup_printf("Compressing into “%s”", base);
    job->label = g_strdup("Compress");
    job_start(job);
}

void ops_extract(GtkWindow *parent, GList *archives, GFile *dest_dir, OpDoneFn done, gpointer data) {
    Job *job = job_new(OP_EXTRACT, parent, archives);
    job->dest_dir = g_object_ref(dest_dir);
    job->done = done;
    job->data = data;
    g_autofree char *what = count_label(archives);
    job->title = g_strdup_printf("Extracting %s", what);
    job->label = g_strdup("Extract");
    job_start(job);
}

/* ---- undo ---- */
static void run_undo(GtkWindow *parent, Undo *u, gboolean is_undo) {
    Job *job = NULL;
    if (u->kind == UNDO_MOVED) {
        job = job_new(OP_MOVE, parent, u->b);
        job->targets = g_list_copy_deep(u->a, ref_copy, NULL);
        job->title = g_strdup_printf("%s %s", is_undo ? "Undoing" : "Redoing", u->label);
    } else if (u->kind == UNDO_TRASHED) {
        job = job_new(OP_RESTORE, parent, u->a);
        job->dest_dir = g_file_new_for_path("/"); /* marks "by original path" */
        job->title = g_strdup_printf("%s %s", is_undo ? "Undoing" : "Redoing", u->label);
    } else {
        job = job_new(OP_TRASH, parent, u->a);
        job->title = g_strdup_printf("%s %s", is_undo ? "Undoing" : "Redoing", u->label);
    }
    job->label = g_strdup(u->label);
    job->is_undo = is_undo;
    job->is_redo = !is_undo;
    job_start(job);
}

void ops_undo(GtkWindow *parent) {
    Undo *u = g_queue_pop_head(&undo_stack);
    if (!u) return;
    run_undo(parent, u, TRUE);
    undo_free(u);
    files_window_reload_all();
}

void ops_redo(GtkWindow *parent) {
    Undo *u = g_queue_pop_head(&redo_stack);
    if (!u) return;
    run_undo(parent, u, FALSE);
    undo_free(u);
    files_window_reload_all();
}

void ops_init(GtkApplication *app) {
    (void)app;
    g_queue_init(&undo_stack);
    g_queue_init(&redo_stack);
}
