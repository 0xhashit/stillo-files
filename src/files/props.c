// Properties: what a file or folder is, its size (folders are counted in the background), dates, where it
// lives, free space, the app that opens it, and its permissions (for files you own).
#include "files.h"
#include <grp.h>
#include <pwd.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    GList *files;
    GCancellable *cancel;
    GMutex lock;
    gint refs;
    gint64 bytes;
    int items, dirs;
    gboolean done;
} Count;

typedef struct {
    GList *files;
    GtkWidget *dialog, *size_label;
    GCancellable *cancel;
    Count *count;
    guint timer;
    GFile *file;
    guint32 mode;
    gboolean is_dir;
} Props;

static void count_unref(Count *c) {
    if (!g_atomic_int_dec_and_test(&c->refs)) return;
    g_list_free_full(c->files, g_object_unref);
    g_object_unref(c->cancel);
    g_mutex_clear(&c->lock);
    g_free(c);
}

static void props_free(gpointer data) {
    Props *p = data;
    g_cancellable_cancel(p->cancel);
    if (p->timer) g_source_remove(p->timer);
    if (p->count) count_unref(p->count);
    g_object_unref(p->cancel);
    g_list_free_full(p->files, g_object_unref);
    g_clear_object(&p->file);
    g_free(p);
}

/* ---- deep size, on a thread; the dialog reads the running totals ---- */
static void publish(Count *c, gint64 bytes, int items, int dirs, gboolean done) {
    g_mutex_lock(&c->lock);
    c->bytes = bytes;
    c->items = items;
    c->dirs = dirs;
    c->done = done;
    g_mutex_unlock(&c->lock);
}

static void walk(Count *c, GFile *f, gint64 *bytes, int *items, int *dirs) {
    if (g_cancellable_is_cancelled(c->cancel)) return;
    g_autoptr(GFileEnumerator) en = g_file_enumerate_children(f, "standard::name,standard::type,standard::size",
                                                              G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, c->cancel, NULL);
    GFileInfo *ci;
    while (en && (ci = g_file_enumerator_next_file(en, c->cancel, NULL))) {
        (*items)++;
        if (g_file_info_get_file_type(ci) == G_FILE_TYPE_DIRECTORY) {
            (*dirs)++;
            g_autoptr(GFile) child = g_file_enumerator_get_child(en, ci);
            walk(c, child, bytes, items, dirs);
        } else {
            *bytes += g_file_info_get_size(ci);
        }
        g_object_unref(ci);
        if ((*items & 255) == 0) publish(c, *bytes, *items, *dirs, FALSE);
    }
}

static gpointer count_thread(gpointer data) {
    Count *c = data;
    gint64 bytes = 0;
    int items = 0, dirs = 0;
    for (GList *l = c->files; l; l = l->next) {
        g_autoptr(GFileInfo) info = g_file_query_info(l->data, "standard::type,standard::size",
                                                      G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, c->cancel, NULL);
        if (!info) continue;
        if (g_file_info_get_file_type(info) == G_FILE_TYPE_DIRECTORY) walk(c, l->data, &bytes, &items, &dirs);
        else {
            bytes += g_file_info_get_size(info);
            if (c->files->next) items++;
        }
    }
    publish(c, bytes, items, dirs, TRUE);
    count_unref(c);
    return NULL;
}

static gboolean update_size(gpointer data) {
    Props *p = data;
    Count *c = p->count;
    g_mutex_lock(&c->lock);
    gint64 bytes = c->bytes;
    int items = c->items;
    gboolean done = c->done;
    g_mutex_unlock(&c->lock);
    g_autofree char *size = g_format_size_full((guint64)bytes, G_FORMAT_SIZE_LONG_FORMAT);
    g_autofree char *text = items ? g_strdup_printf("%s, %d item%s%s", size, items, items == 1 ? "" : "s",
                                                    done ? "" : "…")
                                  : g_strdup_printf("%s%s", size, done ? "" : "…");
    gtk_label_set_text(GTK_LABEL(p->size_label), text);
    if (done) {
        p->timer = 0;
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
}

/* ---- layout helpers ---- */
static int add_row(GtkWidget *grid, int row, const char *key, const char *value, GtkWidget **value_label) {
    GtkWidget *k = gtk_label_new(key);
    gtk_label_set_xalign(GTK_LABEL(k), 1);
    gtk_widget_set_valign(k, GTK_ALIGN_START);
    gtk_style_context_add_class(gtk_widget_get_style_context(k), "prop-key");
    GtkWidget *v = gtk_label_new(value);
    gtk_label_set_xalign(GTK_LABEL(v), 0);
    gtk_label_set_selectable(GTK_LABEL(v), TRUE);
    gtk_label_set_line_wrap(GTK_LABEL(v), TRUE);
    gtk_label_set_line_wrap_mode(GTK_LABEL(v), PANGO_WRAP_WORD_CHAR);
    gtk_label_set_max_width_chars(GTK_LABEL(v), 40);
    gtk_widget_set_can_focus(v, FALSE);
    gtk_grid_attach(GTK_GRID(grid), k, 0, row, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), v, 1, row, 1, 1);
    if (value_label) *value_label = v;
    return row + 1;
}

static char *date_long(GFileInfo *info, const char *attr) {
    if (!g_file_info_has_attribute(info, attr)) return NULL;
    g_autoptr(GDateTime) t = g_date_time_new_from_unix_local((gint64)g_file_info_get_attribute_uint64(info, attr));
    return t ? g_date_time_format(t, "%A, %e %B %Y, %H:%M") : NULL;
}

/* ---- permissions ---- */
enum { ACC_NONE, ACC_READ, ACC_RW };
static const char *const file_access[] = {"None", "Read only", "Read and write"};
static const char *const dir_access[] = {"None", "List files only", "Access files", "Create and delete files"};

static int access_of(guint32 mode, int shift, gboolean dir) {
    gboolean r = mode & (4u << shift), w = mode & (2u << shift), x = mode & (1u << shift);
    if (!dir) return w && r ? ACC_RW : r ? ACC_READ : ACC_NONE;
    if (r && w && x) return 3;
    if (r && x) return 2;
    if (r) return 1;
    return 0;
}

static guint32 apply_access(guint32 mode, int shift, gboolean dir, int level) {
    mode &= ~(7u << shift) | (dir ? 0 : (1u << shift)); /* a file keeps its execute bit */
    guint32 bits = 0;
    if (!dir) bits = level == ACC_RW ? 6 : level == ACC_READ ? 4 : 0;
    else bits = level == 3 ? 7 : level == 2 ? 5 : level == 1 ? 4 : 0;
    return mode | (bits << shift);
}

static void write_mode(Props *p) {
    g_autoptr(GError) error = NULL;
    if (!g_file_set_attribute_uint32(p->file, G_FILE_ATTRIBUTE_UNIX_MODE, p->mode, G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS,
                                     NULL, &error))
        ops_show_error(GTK_WINDOW(p->dialog), "The permissions could not be changed", error);
}

static void access_changed(GtkComboBox *combo, gpointer data) {
    Props *p = data;
    int shift = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(combo), "shift"));
    p->mode = apply_access(p->mode, shift, p->is_dir, gtk_combo_box_get_active(combo));
    write_mode(p);
}

static void exec_toggled(GtkToggleButton *b, gpointer data) {
    Props *p = data;
    if (gtk_toggle_button_get_active(b)) p->mode |= (p->mode & 0444) >> 2;
    else p->mode &= ~0111u;
    write_mode(p);
}

static GtkWidget *access_combo(Props *p, int shift, gboolean editable) {
    GtkWidget *c = gtk_combo_box_text_new();
    const char *const *names = p->is_dir ? dir_access : file_access;
    int n = p->is_dir ? 4 : 3;
    for (int i = 0; i < n; i++) gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(c), names[i]);
    gtk_combo_box_set_active(GTK_COMBO_BOX(c), access_of(p->mode, shift, p->is_dir));
    g_object_set_data(G_OBJECT(c), "shift", GINT_TO_POINTER(shift));
    gtk_widget_set_sensitive(c, editable);
    g_signal_connect(c, "changed", G_CALLBACK(access_changed), p);
    return c;
}

static GtkWidget *permissions_page(Props *p, GFileInfo *info) {
    GtkWidget *grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(grid), 8);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 12);
    gtk_container_set_border_width(GTK_CONTAINER(grid), 18);
    p->mode = g_file_info_get_attribute_uint32(info, G_FILE_ATTRIBUTE_UNIX_MODE);
    guint32 uid = g_file_info_get_attribute_uint32(info, G_FILE_ATTRIBUTE_UNIX_UID);
    guint32 gid = g_file_info_get_attribute_uint32(info, G_FILE_ATTRIBUTE_UNIX_GID);
    gboolean mine = uid == getuid() || getuid() == 0;
    struct passwd *pw = getpwuid(uid);
    struct group *gr = getgrgid(gid);
    g_autofree char *owner = pw ? g_strdup(pw->pw_gecos && *pw->pw_gecos ? pw->pw_gecos : pw->pw_name)
                                : g_strdup_printf("%u", uid);
    char *comma = strchr(owner, ',');
    if (comma) *comma = 0;
    int row = 0;
    if (!mine) {
        GtkWidget *note = gtk_label_new("You are not the owner, so you cannot change these permissions.");
        gtk_label_set_xalign(GTK_LABEL(note), 0);
        gtk_label_set_line_wrap(GTK_LABEL(note), TRUE);
        gtk_style_context_add_class(gtk_widget_get_style_context(note), "dim-label");
        gtk_grid_attach(GTK_GRID(grid), note, 0, row++, 2, 1);
    }
    row = add_row(grid, row, "Owner", owner, NULL);
    GtkWidget *l = gtk_label_new("Access");
    gtk_label_set_xalign(GTK_LABEL(l), 1);
    gtk_style_context_add_class(gtk_widget_get_style_context(l), "prop-key");
    gtk_grid_attach(GTK_GRID(grid), l, 0, row, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), access_combo(p, 6, mine), 1, row++, 1, 1);
    row = add_row(grid, row, "Group", gr ? gr->gr_name : "", NULL);
    l = gtk_label_new("Access");
    gtk_label_set_xalign(GTK_LABEL(l), 1);
    gtk_style_context_add_class(gtk_widget_get_style_context(l), "prop-key");
    gtk_grid_attach(GTK_GRID(grid), l, 0, row, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), access_combo(p, 3, mine), 1, row++, 1, 1);
    l = gtk_label_new("Others");
    gtk_label_set_xalign(GTK_LABEL(l), 1);
    gtk_style_context_add_class(gtk_widget_get_style_context(l), "prop-key");
    gtk_grid_attach(GTK_GRID(grid), l, 0, row, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), access_combo(p, 0, mine), 1, row++, 1, 1);
    if (!p->is_dir) {
        GtkWidget *exec = gtk_check_button_new_with_mnemonic("Allow _executing the file as a program");
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(exec), (p->mode & 0100) != 0);
        gtk_widget_set_sensitive(exec, mine);
        g_signal_connect(exec, "toggled", G_CALLBACK(exec_toggled), p);
        gtk_grid_attach(GTK_GRID(grid), exec, 1, row++, 1, 1);
    }
    g_autofree char *octal = g_strdup_printf("%04o", p->mode & 07777);
    row = add_row(grid, row, "Mode", octal, NULL);
    return grid;
}

/* ---- open with ---- */
static void default_app_changed(GtkAppChooserButton *b, gpointer data) {
    const char *type = data;
    g_autoptr(GAppInfo) app = gtk_app_chooser_get_app_info(GTK_APP_CHOOSER(b));
    if (app) g_app_info_set_as_default_for_type(app, type, NULL);
}

/* ---- the dialog ---- */
void props_show(GtkWindow *parent, GList *files) {
    if (!files) return;
    Props *p = g_new0(Props, 1);
    p->files = g_list_copy_deep(files, ref_copy, NULL);
    p->cancel = g_cancellable_new();
    gboolean single = files->next == NULL;
    g_autoptr(GFileInfo) info = g_file_query_info(files->data, dir_query_attributes(), 0, NULL, NULL);
    const char *name = info ? g_file_info_get_display_name(info) : NULL;
    g_autofree char *base = g_file_get_basename(files->data);
    g_autofree char *title = single ? g_strdup_printf("%s Properties", name ? name : base)
                                    : g_strdup_printf("%u Items", g_list_length(files));
    p->dialog = gtk_dialog_new_with_buttons(title, parent, GTK_DIALOG_DESTROY_WITH_PARENT | GTK_DIALOG_USE_HEADER_BAR,
                                            NULL, NULL);
    gtk_style_context_add_class(gtk_widget_get_style_context(p->dialog), "files-props");
    gtk_window_set_default_size(GTK_WINDOW(p->dialog), 440, -1);
    g_object_set_data_full(G_OBJECT(p->dialog), "props", p, props_free);
    GtkWidget *content = gtk_dialog_get_content_area(GTK_DIALOG(p->dialog));

    GtkWidget *head = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 14);
    gtk_container_set_border_width(GTK_CONTAINER(head), 18);
    GIcon *gicon = info ? g_file_info_get_icon(info) : NULL;
    GtkWidget *img = single && gicon ? gtk_image_new_from_gicon(gicon, GTK_ICON_SIZE_DIALOG)
                                     : gtk_image_new_from_icon_name("edit-copy", GTK_ICON_SIZE_DIALOG);
    gtk_image_set_pixel_size(GTK_IMAGE(img), 64);
    GtkWidget *names = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    gtk_widget_set_valign(names, GTK_ALIGN_CENTER);
    GtkWidget *nl = gtk_label_new(single ? (name ? name : base) : title);
    gtk_label_set_xalign(GTK_LABEL(nl), 0);
    gtk_label_set_line_wrap(GTK_LABEL(nl), TRUE);
    gtk_label_set_line_wrap_mode(GTK_LABEL(nl), PANGO_WRAP_WORD_CHAR);
    gtk_label_set_selectable(GTK_LABEL(nl), TRUE);
    gtk_style_context_add_class(gtk_widget_get_style_context(nl), "prop-title");
    g_autofree char *kind = single ? file_kind(info) : g_strdup("Several items");
    GtkWidget *kl = gtk_label_new(kind);
    gtk_label_set_xalign(GTK_LABEL(kl), 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(kl), "dim-label");
    gtk_box_pack_start(GTK_BOX(names), nl, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(names), kl, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(head), img, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(head), names, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(content), head, FALSE, FALSE, 0);

    GtkWidget *notebook = gtk_notebook_new();
    gtk_notebook_set_show_border(GTK_NOTEBOOK(notebook), FALSE);
    GtkWidget *grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(grid), 8);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 12);
    gtk_container_set_border_width(GTK_CONTAINER(grid), 18);
    int row = 0;
    p->is_dir = info && g_file_info_get_file_type(info) == G_FILE_TYPE_DIRECTORY;
    gboolean needs_count = !single || p->is_dir;
    if (single && !p->is_dir && info) {
        g_autofree char *s = g_format_size_full((guint64)g_file_info_get_size(info), G_FORMAT_SIZE_LONG_FORMAT);
        row = add_row(grid, row, "Size", s, NULL);
    } else {
        row = add_row(grid, row, single ? "Contents" : "Size", "Counting…", &p->size_label);
    }
    g_autoptr(GFile) parent_dir = g_file_get_parent(files->data);
    if (parent_dir) {
        g_autofree char *where = g_file_get_parse_name(parent_dir);
        row = add_row(grid, row, "Location", where, NULL);
    }
    if (single && info) {
        if (g_file_info_get_is_symlink(info)) {
            const char *target = g_file_info_get_symlink_target(info);
            row = add_row(grid, row, "Link to", target ? target : "", NULL);
        }
        const char *ct = g_file_info_get_content_type(info);
        if (ct && !p->is_dir) row = add_row(grid, row, "Type", ct, NULL);
        g_autofree char *created = date_long(info, G_FILE_ATTRIBUTE_TIME_CREATED);
        g_autofree char *modified = date_long(info, G_FILE_ATTRIBUTE_TIME_MODIFIED);
        g_autofree char *accessed = date_long(info, G_FILE_ATTRIBUTE_TIME_ACCESS);
        if (created) row = add_row(grid, row, "Created", created, NULL);
        if (modified) row = add_row(grid, row, "Modified", modified, NULL);
        if (accessed) row = add_row(grid, row, "Accessed", accessed, NULL);
        const char *orig = g_file_info_get_attribute_byte_string(info, G_FILE_ATTRIBUTE_TRASH_ORIG_PATH);
        if (orig) row = add_row(grid, row, "Original location", orig, NULL);
        if (p->is_dir) {
            g_autoptr(GFileInfo) fs = g_file_query_filesystem_info(files->data, "filesystem::*", NULL, NULL);
            if (fs && g_file_info_has_attribute(fs, G_FILE_ATTRIBUTE_FILESYSTEM_FREE)) {
                guint64 freeb = g_file_info_get_attribute_uint64(fs, G_FILE_ATTRIBUTE_FILESYSTEM_FREE);
                guint64 size = g_file_info_get_attribute_uint64(fs, G_FILE_ATTRIBUTE_FILESYSTEM_SIZE);
                g_autofree char *f = g_format_size(freeb), *t = g_format_size(size);
                g_autofree char *text = g_strdup_printf("%s free of %s", f, t);
                row = add_row(grid, row, "Disk", text, NULL);
                if (size) {
                    GtkWidget *bar = gtk_level_bar_new_for_interval(0, 1);
                    gtk_level_bar_set_value(GTK_LEVEL_BAR(bar), 1.0 - (double)freeb / (double)size);
                    gtk_grid_attach(GTK_GRID(grid), bar, 1, row++, 1, 1);
                }
            }
        }
    }
    if (single && info && !p->is_dir && g_file_info_get_content_type(info)) {
        const char *ct = g_file_info_get_content_type(info);
        GtkWidget *k = gtk_label_new("Opens with");
        gtk_label_set_xalign(GTK_LABEL(k), 1);
        gtk_style_context_add_class(gtk_widget_get_style_context(k), "prop-key");
        GtkWidget *chooser = gtk_app_chooser_button_new(ct);
        gtk_app_chooser_button_set_show_default_item(GTK_APP_CHOOSER_BUTTON(chooser), TRUE);
        g_object_set_data_full(G_OBJECT(chooser), "type", g_strdup(ct), g_free);
        g_signal_connect(chooser, "changed", G_CALLBACK(default_app_changed), g_object_get_data(G_OBJECT(chooser), "type"));
        gtk_grid_attach(GTK_GRID(grid), k, 0, row, 1, 1);
        gtk_grid_attach(GTK_GRID(grid), chooser, 1, row++, 1, 1);
    }
    gtk_notebook_append_page(GTK_NOTEBOOK(notebook), grid, gtk_label_new("General"));
    if (single && info && g_file_info_has_attribute(info, G_FILE_ATTRIBUTE_UNIX_MODE) && !g_file_info_get_is_symlink(info)) {
        p->file = g_object_ref(files->data);
        gtk_notebook_append_page(GTK_NOTEBOOK(notebook), permissions_page(p, info), gtk_label_new("Permissions"));
    }
    gtk_notebook_set_show_tabs(GTK_NOTEBOOK(notebook), gtk_notebook_get_n_pages(GTK_NOTEBOOK(notebook)) > 1);
    gtk_box_pack_start(GTK_BOX(content), notebook, TRUE, TRUE, 0);
    gtk_widget_show_all(p->dialog);

    if (needs_count) {
        Count *c = g_new0(Count, 1);
        g_mutex_init(&c->lock);
        c->refs = 2; /* the dialog and the thread */
        c->files = g_list_copy_deep(files, ref_copy, NULL);
        c->cancel = g_object_ref(p->cancel);
        p->count = c;
        p->timer = g_timeout_add(200, update_size, p);
        g_thread_unref(g_thread_new("stillo-props", count_thread, c));
    }
}
