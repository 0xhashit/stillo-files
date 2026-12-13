// Renaming several items at once, Finder style: replace text, add text before or after the name, or give them all
// one name with a running number. A live preview shows every new name and flags clashes before anything changes.
#include "files.h"
#include <string.h>

typedef struct {
    GList *files;
    GPtrArray *names; /* current basenames */
    GtkWidget *dialog, *mode, *stack, *find, *replace, *add_text, *add_where, *format_name, *format_start,
        *format_where, *list, *ok, *case_check;
} Batch;

static void batch_free(gpointer data) {
    Batch *b = data;
    g_list_free_full(b->files, g_object_unref);
    g_ptr_array_unref(b->names);
    g_free(b);
}

static void split(const char *name, char **stem, const char **ext) {
    const char *dot = strrchr(name, '.');
    if (dot == name) dot = NULL;
    *stem = dot ? g_strndup(name, (gsize)(dot - name)) : g_strdup(name);
    *ext = dot ? dot : "";
}

static char *replace_all(const char *text, const char *find, const char *with, gboolean ignore_case) {
    if (!find || !*find) return g_strdup(text);
    GString *out = g_string_new(NULL);
    g_autofree char *hay = ignore_case ? g_utf8_strdown(text, -1) : g_strdup(text);
    g_autofree char *needle = ignore_case ? g_utf8_strdown(find, -1) : g_strdup(find);
    if (strlen(hay) != strlen(text)) { /* lowercasing changed the length: fall back to exact matching */
        g_free(hay);
        g_free(needle);
        hay = g_strdup(text);
        needle = g_strdup(find);
    }
    const char *p = hay;
    const char *src = text;
    size_t n = strlen(needle);
    const char *hit;
    while ((hit = strstr(p, needle))) {
        g_string_append_len(out, src + (p - hay), hit - p);
        g_string_append(out, with);
        p = hit + n;
    }
    g_string_append(out, src + (p - hay));
    return g_string_free(out, FALSE);
}

static GPtrArray *compute(Batch *b) {
    GPtrArray *out = g_ptr_array_new_with_free_func(g_free);
    const char *mode = gtk_stack_get_visible_child_name(GTK_STACK(b->stack));
    int n = (int)b->names->len;
    int digits = n >= 1000 ? 4 : n >= 100 ? 3 : n >= 10 ? 2 : 1;
    int start = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(b->format_start));
    for (int i = 0; i < n; i++) {
        const char *name = b->names->pdata[i];
        g_autofree char *stem = NULL;
        const char *ext;
        split(name, &stem, &ext);
        char *next;
        if (g_str_equal(mode, "replace")) {
            g_autofree char *s = replace_all(stem, gtk_entry_get_text(GTK_ENTRY(b->find)),
                                             gtk_entry_get_text(GTK_ENTRY(b->replace)),
                                             !gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(b->case_check)));
            next = g_strconcat(s, ext, NULL);
        } else if (g_str_equal(mode, "add")) {
            const char *t = gtk_entry_get_text(GTK_ENTRY(b->add_text));
            gboolean before = gtk_combo_box_get_active(GTK_COMBO_BOX(b->add_where)) == 0;
            next = before ? g_strconcat(t, stem, ext, NULL) : g_strconcat(stem, t, ext, NULL);
        } else {
            const char *t = gtk_entry_get_text(GTK_ENTRY(b->format_name));
            gboolean before = gtk_combo_box_get_active(GTK_COMBO_BOX(b->format_where)) == 0;
            g_autofree char *num = g_strdup_printf("%0*d", digits, start + i);
            next = before ? g_strdup_printf("%s %s%s", num, t, ext) : g_strdup_printf("%s %s%s", t, num, ext);
            g_strstrip(next);
        }
        g_ptr_array_add(out, next);
    }
    return out;
}

static void update(Batch *b) {
    g_autoptr(GPtrArray) next = compute(b);
    GList *children = gtk_container_get_children(GTK_CONTAINER(b->list));
    for (GList *c = children; c; c = c->next) gtk_widget_destroy(c->data);
    g_list_free(children);
    GHashTable *seen = g_hash_table_new(g_str_hash, g_str_equal);
    gboolean ok = TRUE, any = FALSE;
    GList *f = b->files;
    for (guint i = 0; i < next->len; i++, f = f->next) {
        const char *old = b->names->pdata[i], *nw = next->pdata[i];
        gboolean changed = !g_str_equal(old, nw);
        any = any || changed;
        const char *problem = NULL;
        if (!*nw) problem = "empty name";
        else if (strchr(nw, '/')) problem = "contains “/”";
        else if (g_hash_table_contains(seen, nw)) problem = "same name twice";
        else if (changed) {
            g_autoptr(GFile) parent = g_file_get_parent(f->data);
            g_autoptr(GFile) dest = parent ? g_file_get_child(parent, nw) : NULL;
            /* clashing with another selected file is fine: the rename runs in two passes */
            gboolean selected = FALSE;
            for (guint j = 0; j < b->names->len; j++) selected = selected || g_str_equal(b->names->pdata[j], nw);
            if (dest && !selected && g_file_query_exists(dest, NULL)) problem = "already exists";
        }
        g_hash_table_add(seen, (gpointer)nw);
        if (problem) ok = FALSE;
        GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        GtkWidget *a = gtk_label_new(old);
        gtk_label_set_ellipsize(GTK_LABEL(a), PANGO_ELLIPSIZE_MIDDLE);
        gtk_label_set_xalign(GTK_LABEL(a), 0);
        gtk_widget_set_size_request(a, 200, -1);
        gtk_label_set_max_width_chars(GTK_LABEL(a), 24);
        GtkWidget *arrow = gtk_image_new_from_icon_name("go-next-symbolic", GTK_ICON_SIZE_MENU);
        g_autofree char *text = problem ? g_strdup_printf("%s  (%s)", nw, problem) : g_strdup(nw);
        GtkWidget *bl = gtk_label_new(text);
        gtk_label_set_ellipsize(GTK_LABEL(bl), PANGO_ELLIPSIZE_MIDDLE);
        gtk_label_set_xalign(GTK_LABEL(bl), 0);
        gtk_widget_set_hexpand(bl, TRUE);
        if (changed && !problem) gtk_style_context_add_class(gtk_widget_get_style_context(bl), "preview-new");
        if (problem) gtk_style_context_add_class(gtk_widget_get_style_context(bl), "error");
        gtk_box_pack_start(GTK_BOX(row), a, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(row), arrow, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(row), bl, TRUE, TRUE, 0);
        gtk_container_add(GTK_CONTAINER(b->list), row);
    }
    g_hash_table_unref(seen);
    gtk_widget_show_all(b->list);
    gtk_widget_set_sensitive(b->ok, ok && any);
}

static void changed(GtkWidget *w, gpointer data) {
    (void)w;
    update(data);
}

static void response(GtkDialog *d, int resp, gpointer data) {
    Batch *b = data;
    if (resp == GTK_RESPONSE_OK) {
        g_autoptr(GPtrArray) next = compute(b);
        GList *names = NULL;
        for (guint i = 0; i < next->len; i++) names = g_list_append(names, next->pdata[i]);
        ops_batch_rename(gtk_window_get_transient_for(GTK_WINDOW(d)), b->files, names);
        g_list_free(names);
    }
    gtk_widget_destroy(GTK_WIDGET(d));
}

static GtkWidget *labeled(GtkWidget *grid, int row, const char *text, GtkWidget *w) {
    GtkWidget *l = gtk_label_new(text);
    gtk_label_set_xalign(GTK_LABEL(l), 1);
    gtk_grid_attach(GTK_GRID(grid), l, 0, row, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), w, 1, row, 1, 1);
    gtk_widget_set_hexpand(w, TRUE);
    return w;
}

static GtkWidget *page_grid(void) {
    GtkWidget *g = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(g), 8);
    gtk_grid_set_column_spacing(GTK_GRID(g), 10);
    return g;
}

static void mode_changed(GtkComboBox *c, gpointer data) {
    Batch *b = data;
    gtk_stack_set_visible_child_name(GTK_STACK(b->stack), gtk_combo_box_get_active_id(c));
    update(b);
}

void rename_batch_show(GtkWindow *parent, GList *files) {
    Batch *b = g_new0(Batch, 1);
    b->files = g_list_copy_deep(files, ref_copy, NULL);
    b->names = g_ptr_array_new_with_free_func(g_free);
    for (GList *l = files; l; l = l->next) g_ptr_array_add(b->names, g_file_get_basename(l->data));
    g_autofree char *title = g_strdup_printf("Rename %u Items", g_list_length(files));
    b->dialog = gtk_dialog_new_with_buttons(title, parent,
                                            GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT | GTK_DIALOG_USE_HEADER_BAR,
                                            "_Cancel", GTK_RESPONSE_CANCEL, "_Rename", GTK_RESPONSE_OK, NULL);
    gtk_style_context_add_class(gtk_widget_get_style_context(b->dialog), "files-rename");
    gtk_window_set_default_size(GTK_WINDOW(b->dialog), 560, 460);
    b->ok = gtk_dialog_get_widget_for_response(GTK_DIALOG(b->dialog), GTK_RESPONSE_OK);
    gtk_style_context_add_class(gtk_widget_get_style_context(b->ok), "suggested-action");
    g_object_set_data_full(G_OBJECT(b->dialog), "batch", b, batch_free);
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_container_set_border_width(GTK_CONTAINER(box), 18);

    b->mode = gtk_combo_box_text_new();
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(b->mode), "replace", "Replace Text");
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(b->mode), "add", "Add Text");
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(b->mode), "format", "Format");
    gtk_box_pack_start(GTK_BOX(box), b->mode, FALSE, FALSE, 0);

    b->stack = gtk_stack_new();
    gtk_stack_set_homogeneous(GTK_STACK(b->stack), FALSE);
    GtkWidget *g = page_grid();
    b->find = labeled(g, 0, "Find", gtk_entry_new());
    b->replace = labeled(g, 1, "Replace with", gtk_entry_new());
    b->case_check = gtk_check_button_new_with_label("Match case");
    gtk_grid_attach(GTK_GRID(g), b->case_check, 1, 2, 1, 1);
    gtk_stack_add_named(GTK_STACK(b->stack), g, "replace");
    g = page_grid();
    b->add_text = labeled(g, 0, "Text", gtk_entry_new());
    b->add_where = gtk_combo_box_text_new();
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(b->add_where), "before the name");
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(b->add_where), "after the name");
    gtk_combo_box_set_active(GTK_COMBO_BOX(b->add_where), 1);
    labeled(g, 1, "Where", b->add_where);
    gtk_stack_add_named(GTK_STACK(b->stack), g, "add");
    g = page_grid();
    b->format_name = labeled(g, 0, "Name", gtk_entry_new());
    gtk_entry_set_text(GTK_ENTRY(b->format_name), "File");
    b->format_start = labeled(g, 1, "Start numbers at", gtk_spin_button_new_with_range(0, 100000, 1));
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(b->format_start), 1);
    b->format_where = gtk_combo_box_text_new();
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(b->format_where), "number before the name");
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(b->format_where), "number after the name");
    gtk_combo_box_set_active(GTK_COMBO_BOX(b->format_where), 1);
    labeled(g, 2, "Where", b->format_where);
    gtk_stack_add_named(GTK_STACK(b->stack), g, "format");
    gtk_box_pack_start(GTK_BOX(box), b->stack, FALSE, FALSE, 0);

    GtkWidget *sw = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_shadow_type(GTK_SCROLLED_WINDOW(sw), GTK_SHADOW_IN);
    b->list = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    gtk_container_set_border_width(GTK_CONTAINER(b->list), 10);
    gtk_container_add(GTK_CONTAINER(sw), b->list);
    gtk_box_pack_start(GTK_BOX(box), sw, TRUE, TRUE, 0);
    gtk_container_add(GTK_CONTAINER(gtk_dialog_get_content_area(GTK_DIALOG(b->dialog))), box);

    GtkWidget *entries[] = {b->find, b->replace, b->add_text, b->format_name};
    for (guint i = 0; i < G_N_ELEMENTS(entries); i++) g_signal_connect(entries[i], "changed", G_CALLBACK(changed), b);
    g_signal_connect(b->format_start, "value-changed", G_CALLBACK(changed), b);
    g_signal_connect(b->add_where, "changed", G_CALLBACK(changed), b);
    g_signal_connect(b->format_where, "changed", G_CALLBACK(changed), b);
    g_signal_connect(b->case_check, "toggled", G_CALLBACK(changed), b);
    g_signal_connect(b->mode, "changed", G_CALLBACK(mode_changed), b);
    g_signal_connect(b->dialog, "response", G_CALLBACK(response), b);
    gtk_widget_show_all(b->dialog);
    gtk_combo_box_set_active_id(GTK_COMBO_BOX(b->mode), "replace");
    gtk_widget_grab_focus(b->find);
}
