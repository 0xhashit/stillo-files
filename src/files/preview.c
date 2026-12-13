// Quick Look: Space shows the selected file large, over the window (images, text and code, PDFs when
// poppler-glib is there, video and audio as their thumbnail, folders with their size), and Space or Escape closes
// it. Arrow keys keep moving the selection underneath, and the preview follows. The column view's last column
// uses the same pieces for its preview of the selected file.
#include "window.h"
#include <string.h>
#ifdef HAVE_POPPLER
#include <poppler.h>
#endif

typedef struct {
    FilesWindow *win;
    GtkWidget *backdrop, *card, *title, *meta, *body, *open;
    GFile *file;
    GCancellable *cancel;
} Preview;

static const char *ctype(GFileInfo *info) {
    const char *t = info ? g_file_info_get_attribute_string(info, G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE) : NULL;
    if (!t && info) t = g_file_info_get_attribute_string(info, G_FILE_ATTRIBUTE_STANDARD_FAST_CONTENT_TYPE);
    return t ? t : "application/octet-stream";
}

static gboolean is_text(const char *type) {
    static const char *const extra[] = {"application/json", "application/xml", "application/x-shellscript",
                                        "application/javascript", "application/x-yaml", "application/toml",
                                        "application/x-desktop", "application/sql", "application/x-perl",
                                        "application/x-php", "application/x-ruby", "inode/x-empty", NULL};
    if (g_content_type_is_a(type, "text/plain")) return TRUE;
    for (int i = 0; extra[i]; i++)
        if (g_content_type_is_a(type, extra[i])) return TRUE;
    return FALSE;
}

static gboolean is_image(const char *type) {
    if (!g_str_has_prefix(type, "image/")) return FALSE;
    GSList *formats = gdk_pixbuf_get_formats();
    gboolean ok = FALSE;
    for (GSList *l = formats; l && !ok; l = l->next) {
        char **types = gdk_pixbuf_format_get_mime_types(l->data);
        for (char **m = types; m && *m && !ok; m++) ok = g_str_equal(*m, type);
        g_strfreev(types);
    }
    g_slist_free(formats);
    return ok;
}

static GtkWidget *big_icon(GtkWidget *ref, GFile *file, GFileInfo *info, int size) {
    GIcon *icon = info ? g_file_info_get_icon(info) : NULL;
    cairo_surface_t *s = icon_surface(ref, file, info, icon, size, TRUE);
    GtkWidget *img = s ? gtk_image_new_from_surface(s) : gtk_image_new_from_icon_name("text-x-generic", GTK_ICON_SIZE_DIALOG);
    if (s) cairo_surface_destroy(s);
    return img;
}

static char *meta_line(GFileInfo *info) {
    if (!info) return g_strdup("");
    g_autofree char *kind = file_kind(info);
    gint64 mtime = (gint64)g_file_info_get_attribute_uint64(info, G_FILE_ATTRIBUTE_TIME_MODIFIED);
    g_autofree char *date = format_date(mtime);
    if (g_file_info_get_file_type(info) == G_FILE_TYPE_DIRECTORY) return g_strdup_printf("%s · Modified %s", kind, date);
    g_autofree char *size = format_size(g_file_info_get_size(info));
    return g_strdup_printf("%s · %s · Modified %s", kind, size, date);
}

/* ---- loading the content ---- */
typedef struct {
    GtkWidget *box; /* where the result goes; weak */
    int width, height;
    GCancellable *cancel;
} Load;

static void load_free(Load *l) {
    if (l->box) g_object_remove_weak_pointer(G_OBJECT(l->box), (gpointer *)&l->box);
    g_clear_object(&l->cancel);
    g_free(l);
}

static void set_body(GtkWidget *box, GtkWidget *child) {
    GList *children = gtk_container_get_children(GTK_CONTAINER(box));
    for (GList *c = children; c; c = c->next) gtk_widget_destroy(c->data);
    g_list_free(children);
    gtk_box_pack_start(GTK_BOX(box), child, TRUE, TRUE, 0);
    gtk_widget_show_all(child);
}

static void image_ready(GObject *src, GAsyncResult *res, gpointer data) {
    (void)src;
    Load *l = data;
    g_autoptr(GError) error = NULL;
    g_autoptr(GdkPixbuf) pb = gdk_pixbuf_new_from_stream_finish(res, &error);
    if (pb && l->box) {
        g_autoptr(GdkPixbuf) rotated = gdk_pixbuf_apply_embedded_orientation(pb);
        int scale = gtk_widget_get_scale_factor(l->box);
        cairo_surface_t *s = gdk_cairo_surface_create_from_pixbuf(rotated, scale, gtk_widget_get_window(l->box));
        GtkWidget *img = gtk_image_new_from_surface(s);
        cairo_surface_destroy(s);
        set_body(l->box, img);
    }
    load_free(l);
}

static void image_opened(GObject *src, GAsyncResult *res, gpointer data) {
    Load *l = data;
    g_autoptr(GFileInputStream) in = g_file_read_finish(G_FILE(src), res, NULL);
    if (!in || !l->box) {
        load_free(l);
        return;
    }
    int scale = gtk_widget_get_scale_factor(l->box);
    gdk_pixbuf_new_from_stream_at_scale_async(G_INPUT_STREAM(in), l->width * scale, l->height * scale, TRUE, l->cancel,
                                              image_ready, l);
}

static void text_ready(GObject *src, GAsyncResult *res, gpointer data) {
    Load *l = data;
    g_autoptr(GBytes) bytes = NULL;
    g_autoptr(GFileInputStream) in = g_file_read_finish(G_FILE(src), res, NULL);
    if (in) bytes = g_input_stream_read_bytes(G_INPUT_STREAM(in), 128 * 1024, l->cancel, NULL);
    if (bytes && l->box) {
        gsize n;
        const char *raw = g_bytes_get_data(bytes, &n);
        g_autofree char *text = g_utf8_make_valid(raw ? raw : "", (gssize)n);
        GtkWidget *sw = gtk_scrolled_window_new(NULL, NULL);
        GtkWidget *tv = gtk_text_view_new();
        gtk_text_view_set_editable(GTK_TEXT_VIEW(tv), FALSE);
        gtk_text_view_set_cursor_visible(GTK_TEXT_VIEW(tv), FALSE);
        gtk_text_view_set_monospace(GTK_TEXT_VIEW(tv), TRUE);
        gtk_text_view_set_left_margin(GTK_TEXT_VIEW(tv), 16);
        gtk_text_view_set_right_margin(GTK_TEXT_VIEW(tv), 16);
        gtk_text_view_set_top_margin(GTK_TEXT_VIEW(tv), 12);
        gtk_text_view_set_bottom_margin(GTK_TEXT_VIEW(tv), 12);
        gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(tv), GTK_WRAP_WORD_CHAR);
        gtk_widget_set_can_focus(tv, FALSE);
        gtk_text_buffer_set_text(gtk_text_view_get_buffer(GTK_TEXT_VIEW(tv)), text, -1);
        gtk_container_add(GTK_CONTAINER(sw), tv);
        set_body(l->box, sw);
    }
    load_free(l);
}

#ifdef HAVE_POPPLER
static gboolean draw_pdf(GtkWidget *w, cairo_t *cr, gpointer data) {
    PopplerPage *page = data;
    double pw, ph;
    poppler_page_get_size(page, &pw, &ph);
    int aw = gtk_widget_get_allocated_width(w), ah = gtk_widget_get_allocated_height(w);
    double s = MIN((aw - 24) / pw, (ah - 24) / ph);
    double x = (aw - pw * s) / 2, y = (ah - ph * s) / 2;
    cairo_set_source_rgba(cr, 0, 0, 0, 0.18);
    cairo_rectangle(cr, x + 1, y + 2, pw * s, ph * s);
    cairo_fill(cr);
    cairo_set_source_rgb(cr, 1, 1, 1);
    cairo_rectangle(cr, x, y, pw * s, ph * s);
    cairo_fill(cr);
    cairo_translate(cr, x, y);
    cairo_scale(cr, s, s);
    poppler_page_render(page, cr);
    return TRUE;
}
#endif

static void load_content(GtkWidget *box, GFile *file, GFileInfo *info, int width, int height, GCancellable *cancel,
                         gboolean full) {
    const char *type = ctype(info);
    gboolean dir = info && g_file_info_get_file_type(info) == G_FILE_TYPE_DIRECTORY;
    set_body(box, big_icon(box, file, info, full ? 256 : 128));
    if (dir || !info) return;
    Load *l = g_new0(Load, 1);
    l->box = box;
    g_object_add_weak_pointer(G_OBJECT(box), (gpointer *)&l->box);
    l->width = width;
    l->height = height;
    l->cancel = cancel ? g_object_ref(cancel) : g_cancellable_new();
    if (is_image(type) && g_file_info_get_size(info) < 150 * 1024 * 1024) {
        g_file_read_async(file, G_PRIORITY_DEFAULT, l->cancel, image_opened, l);
        return;
    }
    if (full && is_text(type)) {
        g_file_read_async(file, G_PRIORITY_DEFAULT, l->cancel, text_ready, l);
        return;
    }
#ifdef HAVE_POPPLER
    if (full && g_content_type_is_a(type, "application/pdf")) {
        g_autofree char *uri = g_file_get_uri(file);
        PopplerDocument *doc = poppler_document_new_from_file(uri, NULL, NULL);
        PopplerPage *page = doc && poppler_document_get_n_pages(doc) > 0 ? poppler_document_get_page(doc, 0) : NULL;
        if (page) {
            GtkWidget *area = gtk_drawing_area_new();
            g_object_set_data_full(G_OBJECT(area), "page", page, g_object_unref);
            g_object_set_data_full(G_OBJECT(area), "doc", doc, g_object_unref);
            g_signal_connect(area, "draw", G_CALLBACK(draw_pdf), page);
            set_body(box, area);
            load_free(l);
            return;
        }
        g_clear_object(&doc);
    }
#endif
    load_free(l);
}

/* ---- the Quick Look card ---- */
static Preview *get(FilesWindow *win) { return g_object_get_data(G_OBJECT(win->window), "stillo-preview"); }

gboolean preview_is_open(FilesWindow *win) {
    Preview *p = get(win);
    return p && gtk_widget_get_visible(p->backdrop);
}

void preview_close(FilesWindow *win) {
    Preview *p = get(win);
    if (!p) return;
    if (p->cancel) g_cancellable_cancel(p->cancel);
    gtk_widget_hide(p->backdrop);
    if (win->current) view_focus(win->current);
}

static gboolean backdrop_click(GtkWidget *w, GdkEventButton *ev, gpointer data) {
    Preview *p = data;
    GtkAllocation a;
    gtk_widget_get_allocation(p->card, &a);
    int x, y;
    gtk_widget_translate_coordinates(w, p->card, (int)ev->x, (int)ev->y, &x, &y);
    if (x < 0 || y < 0 || x > a.width || y > a.height) preview_close(p->win);
    return TRUE;
}

static void open_clicked(GtkButton *b, gpointer data) {
    (void)b;
    Preview *p = data;
    if (!p->file) return;
    preview_close(p->win);
    g_action_group_activate_action(G_ACTION_GROUP(p->win->window), "open", NULL);
}

static void close_clicked(GtkButton *b, gpointer data) {
    (void)b;
    preview_close(((Preview *)data)->win);
}

static void preview_free(gpointer data) {
    Preview *p = data;
    if (p->cancel) g_cancellable_cancel(p->cancel);
    g_clear_object(&p->cancel);
    g_clear_object(&p->file);
    g_free(p);
}

static Preview *build(FilesWindow *win) {
    Preview *p = g_new0(Preview, 1);
    p->win = win;
    p->backdrop = gtk_event_box_new();
    gtk_widget_set_name(p->backdrop, "quick-look-backdrop");
    g_signal_connect(p->backdrop, "button-press-event", G_CALLBACK(backdrop_click), p);
    p->card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(p->card), "quick-look");
    gtk_widget_set_halign(p->card, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(p->card, GTK_ALIGN_CENTER);
    GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_style_context_add_class(gtk_widget_get_style_context(bar), "ql-bar");
    GtkWidget *close = gtk_button_new_from_icon_name("window-close-symbolic", GTK_ICON_SIZE_MENU);
    gtk_button_set_relief(GTK_BUTTON(close), GTK_RELIEF_NONE);
    gtk_widget_set_tooltip_text(close, "Close (Space)");
    g_signal_connect(close, "clicked", G_CALLBACK(close_clicked), p);
    GtkWidget *titles = gtk_box_new(GTK_ORIENTATION_VERTICAL, 1);
    p->title = gtk_label_new("");
    gtk_style_context_add_class(gtk_widget_get_style_context(p->title), "ql-title");
    gtk_label_set_ellipsize(GTK_LABEL(p->title), PANGO_ELLIPSIZE_MIDDLE);
    p->meta = gtk_label_new("");
    gtk_style_context_add_class(gtk_widget_get_style_context(p->meta), "ql-meta");
    gtk_label_set_ellipsize(GTK_LABEL(p->meta), PANGO_ELLIPSIZE_END);
    gtk_box_pack_start(GTK_BOX(titles), p->title, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(titles), p->meta, FALSE, FALSE, 0);
    p->open = gtk_button_new_with_label("Open");
    gtk_style_context_add_class(gtk_widget_get_style_context(p->open), "suggested-action");
    gtk_widget_set_valign(p->open, GTK_ALIGN_CENTER);
    g_signal_connect(p->open, "clicked", G_CALLBACK(open_clicked), p);
    gtk_box_pack_start(GTK_BOX(bar), close, FALSE, FALSE, 0);
    gtk_box_set_center_widget(GTK_BOX(bar), titles);
    gtk_box_pack_end(GTK_BOX(bar), p->open, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(p->card), bar, FALSE, FALSE, 0);
    p->body = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(p->body), "ql-body");
    gtk_box_pack_start(GTK_BOX(p->card), p->body, TRUE, TRUE, 0);
    gtk_container_add(GTK_CONTAINER(p->backdrop), p->card);
    gtk_widget_set_can_focus(close, FALSE);
    gtk_widget_set_can_focus(p->open, FALSE);
    gtk_overlay_add_overlay(GTK_OVERLAY(win->overlay), p->backdrop);
    gtk_widget_set_no_show_all(p->backdrop, TRUE);
    g_object_set_data_full(G_OBJECT(win->window), "stillo-preview", p, preview_free);
    return p;
}

static void show_file(Preview *p, GFile *file, GFileInfo *info) {
    if (p->cancel) g_cancellable_cancel(p->cancel);
    g_clear_object(&p->cancel);
    p->cancel = g_cancellable_new();
    g_set_object(&p->file, file);
    GtkAllocation a;
    gtk_widget_get_allocation(p->win->overlay, &a);
    int w = MAX(320, a.width * 78 / 100), h = MAX(240, a.height * 82 / 100);
    gtk_widget_set_size_request(p->card, w, h);
    const char *name = info ? g_file_info_get_display_name(info) : NULL;
    g_autofree char *base = name ? NULL : g_file_get_basename(file);
    gtk_label_set_text(GTK_LABEL(p->title), name ? name : base);
    g_autofree char *meta = meta_line(info);
    gtk_label_set_text(GTK_LABEL(p->meta), meta);
    gboolean dir = info && g_file_info_get_file_type(info) == G_FILE_TYPE_DIRECTORY;
    g_autofree char *open_label = NULL;
    if (!dir && info) {
        g_autoptr(GAppInfo) app = g_app_info_get_default_for_type(ctype(info), FALSE);
        if (app) open_label = g_strdup_printf("Open with %s", g_app_info_get_display_name(app));
    }
    gtk_button_set_label(GTK_BUTTON(p->open), open_label ? open_label : "Open");
    load_content(p->body, file, info, w - 32, h - 90, p->cancel, TRUE);
}

void preview_follow(FilesWindow *win) {
    Preview *p = get(win);
    if (!p || !win->current) return;
    GList *infos = NULL;
    GList *files = tab_selection(win->current, &infos);
    if (files) show_file(p, files->data, infos->data);
    else preview_close(win);
    g_list_free_full(files, g_object_unref);
    g_list_free_full(infos, g_object_unref);
}

void preview_toggle(FilesWindow *win) {
    if (preview_is_open(win)) {
        preview_close(win);
        return;
    }
    Preview *p = get(win);
    if (!p) p = build(win);
    GList *infos = NULL;
    GList *files = win->current ? tab_selection(win->current, &infos) : NULL;
    if (files) {
        gtk_widget_show_all(p->card); // show_all stops at the no-show-all backdrop
        gtk_widget_show(p->backdrop);
        show_file(p, files->data, infos->data);
    }
    g_list_free_full(files, g_object_unref);
    g_list_free_full(infos, g_object_unref);
}

/* ---- the column view's preview ---- */
typedef struct {
    GtkWidget *image_box, *name, *grid;
    GCancellable *cancel;
} Pane;

static void pane_free(gpointer data) {
    Pane *p = data;
    if (p->cancel) g_cancellable_cancel(p->cancel);
    g_clear_object(&p->cancel);
    g_free(p);
}

GtkWidget *preview_pane_new(void) {
    Pane *p = g_new0(Pane, 1);
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 14);
    gtk_style_context_add_class(gtk_widget_get_style_context(box), "column-preview");
    gtk_widget_set_size_request(box, 260, -1);
    p->image_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_size_request(p->image_box, -1, 220);
    p->name = gtk_label_new("");
    gtk_style_context_add_class(gtk_widget_get_style_context(p->name), "preview-name");
    gtk_label_set_line_wrap(GTK_LABEL(p->name), TRUE);
    gtk_label_set_line_wrap_mode(GTK_LABEL(p->name), PANGO_WRAP_WORD_CHAR);
    gtk_label_set_justify(GTK_LABEL(p->name), GTK_JUSTIFY_CENTER);
    gtk_label_set_max_width_chars(GTK_LABEL(p->name), 30);
    p->grid = gtk_grid_new();
    gtk_grid_set_column_spacing(GTK_GRID(p->grid), 10);
    gtk_grid_set_row_spacing(GTK_GRID(p->grid), 4);
    gtk_widget_set_halign(p->grid, GTK_ALIGN_CENTER);
    gtk_box_pack_start(GTK_BOX(box), p->image_box, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), p->name, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), p->grid, FALSE, FALSE, 0);
    g_object_set_data_full(G_OBJECT(box), "pane", p, pane_free);
    return box;
}

static void pane_row(Pane *p, int row, const char *key, const char *value) {
    GtkWidget *k = gtk_label_new(key), *v = gtk_label_new(value);
    gtk_label_set_xalign(GTK_LABEL(k), 1);
    gtk_label_set_xalign(GTK_LABEL(v), 0);
    gtk_label_set_ellipsize(GTK_LABEL(v), PANGO_ELLIPSIZE_MIDDLE);
    gtk_label_set_max_width_chars(GTK_LABEL(v), 24);
    gtk_style_context_add_class(gtk_widget_get_style_context(k), "preview-key");
    gtk_style_context_add_class(gtk_widget_get_style_context(v), "preview-value");
    gtk_grid_attach(GTK_GRID(p->grid), k, 0, row, 1, 1);
    gtk_grid_attach(GTK_GRID(p->grid), v, 1, row, 1, 1);
}

void preview_pane_show(GtkWidget *pane, GFile *file, GFileInfo *info) {
    Pane *p = g_object_get_data(G_OBJECT(pane), "pane");
    if (p->cancel) g_cancellable_cancel(p->cancel);
    g_clear_object(&p->cancel);
    p->cancel = g_cancellable_new();
    load_content(p->image_box, file, info, 208, 208, p->cancel, FALSE);
    gtk_label_set_text(GTK_LABEL(p->name), info ? g_file_info_get_display_name(info) : "");
    GList *children = gtk_container_get_children(GTK_CONTAINER(p->grid));
    for (GList *c = children; c; c = c->next) gtk_widget_destroy(c->data);
    g_list_free(children);
    if (!info) {
        gtk_container_foreach(GTK_CONTAINER(pane), (GtkCallback)(void (*)(void))gtk_widget_show_all, NULL);
        return;
    }
    int row = 0;
    g_autofree char *kind = file_kind(info);
    pane_row(p, row++, "Kind", kind);
    if (g_file_info_get_file_type(info) != G_FILE_TYPE_DIRECTORY) {
        g_autofree char *size = format_size(g_file_info_get_size(info));
        pane_row(p, row++, "Size", size);
    }
    if (g_file_info_has_attribute(info, G_FILE_ATTRIBUTE_TIME_CREATED)) {
        g_autofree char *d = format_date((gint64)g_file_info_get_attribute_uint64(info, G_FILE_ATTRIBUTE_TIME_CREATED));
        pane_row(p, row++, "Created", d);
    }
    g_autofree char *m = format_date((gint64)g_file_info_get_attribute_uint64(info, G_FILE_ATTRIBUTE_TIME_MODIFIED));
    pane_row(p, row++, "Modified", m);
    /* show_all stops at a no-show-all widget, so show the children one by one */
    gtk_container_foreach(GTK_CONTAINER(pane), (GtkCallback)(void (*)(void))gtk_widget_show_all, NULL);
}
