// Connect to Server, and mounting a location on demand: GVfs does the work (smb, sftp, ftp, dav, nfs, afp) and
// GtkMountOperation asks for user names and passwords, which GNOME Keyring can keep.
#include "files.h"
#include <string.h>

typedef struct {
    GFile *location;
    void (*done)(GFile *, const GError *, gpointer);
    gpointer data;
} Mount;

static void mounted(GObject *src, GAsyncResult *res, gpointer data) {
    Mount *m = data;
    g_autoptr(GError) error = NULL;
    gboolean ok = g_file_mount_enclosing_volume_finish(G_FILE(src), res, &error);
    if (!ok && g_error_matches(error, G_IO_ERROR, G_IO_ERROR_ALREADY_MOUNTED)) {
        ok = TRUE;
        g_clear_error(&error);
    }
    if (m->done) m->done(m->location, ok ? NULL : error, m->data);
    g_object_unref(m->location);
    g_free(m);
}

void mount_location(GtkWindow *parent, GFile *location, void (*done)(GFile *, const GError *, gpointer), gpointer data) {
    Mount *m = g_new0(Mount, 1);
    m->location = g_object_ref(location);
    m->done = done;
    m->data = data;
    GMountOperation *op = gtk_mount_operation_new(parent);
    g_file_mount_enclosing_volume(location, G_MOUNT_MOUNT_NONE, op, NULL, mounted, m);
    g_object_unref(op);
}

/* ---- recent servers ---- */
static char *servers_path(void) {
    return g_build_filename(g_get_user_data_dir(), "stillo", "files", "servers", NULL);
}

static char **load_servers(void) {
    g_autofree char *path = servers_path();
    g_autofree char *text = NULL;
    if (!g_file_get_contents(path, &text, NULL, NULL)) return g_new0(char *, 1);
    return g_strsplit(g_strstrip(text), "\n", -1);
}

static void remember_server(const char *uri) {
    g_auto(GStrv) old = load_servers();
    GString *s = g_string_new(uri);
    int n = 1;
    for (char **l = old; *l && n < 12; l++) {
        if (!**l || g_str_equal(*l, uri)) continue;
        g_string_append_printf(s, "\n%s", *l);
        n++;
    }
    g_autofree char *path = servers_path();
    g_autofree char *dir = g_path_get_dirname(path);
    g_mkdir_with_parents(dir, 0700);
    g_file_set_contents(path, s->str, -1, NULL);
    g_string_free(s, TRUE);
}

typedef struct {
    GtkWidget *dialog, *entry, *status, *connect;
    void (*opened)(GFile *, gpointer);
    gpointer data;
    char *uri;
} Connect;

static void connect_free(gpointer p) {
    Connect *c = p;
    g_free(c->uri);
    g_free(c);
}

static void connect_done(GFile *location, const GError *error, gpointer data) {
    Connect *c = data;
    gtk_widget_set_sensitive(c->connect, TRUE);
    gtk_widget_set_sensitive(c->entry, TRUE);
    if (error) {
        if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_FAILED_HANDLED)) {
            gtk_label_set_text(GTK_LABEL(c->status), "");
        } else {
            g_autofree char *t = g_strdup_printf("Could not connect: %s", error->message);
            gtk_label_set_text(GTK_LABEL(c->status), t);
        }
        g_object_unref(c->dialog);
        return;
    }
    remember_server(c->uri);
    if (c->opened) c->opened(location, c->data);
    gtk_widget_destroy(c->dialog);
    g_object_unref(c->dialog);
}

static char *normalize(const char *text) {
    g_autofree char *t = g_strstrip(g_strdup(text));
    if (!*t) return NULL;
    if (strstr(t, "://")) return g_steal_pointer(&t);
    if (g_str_has_prefix(t, "\\\\")) { /* \\server\share */
        g_strdelimit(t, "\\", '/');
        return g_strconcat("smb:", t, NULL);
    }
    return g_strconcat("smb://", t, NULL);
}

static void do_connect(Connect *c) {
    g_free(c->uri);
    c->uri = normalize(gtk_entry_get_text(GTK_ENTRY(c->entry)));
    if (!c->uri) return;
    g_autoptr(GFile) loc = g_file_new_for_uri(c->uri);
    gtk_label_set_text(GTK_LABEL(c->status), "Connecting…");
    gtk_widget_set_sensitive(c->connect, FALSE);
    gtk_widget_set_sensitive(c->entry, FALSE);
    g_object_ref(c->dialog);
    mount_location(GTK_WINDOW(c->dialog), loc, connect_done, c);
}

static void response(GtkDialog *d, int resp, gpointer data) {
    Connect *c = data;
    if (resp == GTK_RESPONSE_OK) do_connect(c);
    else gtk_widget_destroy(GTK_WIDGET(d));
}

static void recent_activated(GtkListBox *box, GtkListBoxRow *row, gpointer data) {
    (void)box;
    Connect *c = data;
    gtk_entry_set_text(GTK_ENTRY(c->entry), g_object_get_data(G_OBJECT(row), "uri"));
    do_connect(c);
}

void connect_dialog_show(GtkWindow *parent, void (*opened)(GFile *, gpointer), gpointer data) {
    Connect *c = g_new0(Connect, 1);
    c->opened = opened;
    c->data = data;
    c->dialog = gtk_dialog_new_with_buttons("Connect to Server", parent,
                                            GTK_DIALOG_DESTROY_WITH_PARENT | GTK_DIALOG_USE_HEADER_BAR, "_Cancel",
                                            GTK_RESPONSE_CANCEL, "C_onnect", GTK_RESPONSE_OK, NULL);
    gtk_window_set_default_size(GTK_WINDOW(c->dialog), 460, -1);
    g_object_set_data_full(G_OBJECT(c->dialog), "connect", c, connect_free);
    c->connect = gtk_dialog_get_widget_for_response(GTK_DIALOG(c->dialog), GTK_RESPONSE_OK);
    gtk_style_context_add_class(gtk_widget_get_style_context(c->connect), "suggested-action");
    gtk_dialog_set_default_response(GTK_DIALOG(c->dialog), GTK_RESPONSE_OK);
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    gtk_container_set_border_width(GTK_CONTAINER(box), 18);
    GtkWidget *label = gtk_label_new("Server Address");
    gtk_label_set_xalign(GTK_LABEL(label), 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(label), "op-title");
    c->entry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(c->entry), "smb://nas/share or sftp://user@host");
    gtk_entry_set_activates_default(GTK_ENTRY(c->entry), TRUE);
    GtkWidget *hint = gtk_label_new("Windows shares (smb), SSH (sftp), FTP, WebDAV (dav, davs), NFS and AFP.");
    gtk_label_set_xalign(GTK_LABEL(hint), 0);
    gtk_label_set_line_wrap(GTK_LABEL(hint), TRUE);
    gtk_style_context_add_class(gtk_widget_get_style_context(hint), "dim-label");
    c->status = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(c->status), 0);
    gtk_label_set_line_wrap(GTK_LABEL(c->status), TRUE);
    gtk_box_pack_start(GTK_BOX(box), label, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), c->entry, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), hint, FALSE, FALSE, 0);
    g_auto(GStrv) servers = load_servers();
    if (servers[0] && *servers[0]) {
        GtkWidget *rl = gtk_label_new("Recent Servers");
        gtk_label_set_xalign(GTK_LABEL(rl), 0);
        gtk_style_context_add_class(gtk_widget_get_style_context(rl), "op-title");
        gtk_widget_set_margin_top(rl, 8);
        GtkWidget *list = gtk_list_box_new();
        gtk_style_context_add_class(gtk_widget_get_style_context(list), "frame");
        for (char **s = servers; *s; s++) {
            if (!**s) continue;
            GtkWidget *row = gtk_list_box_row_new();
            GtkWidget *rbox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
            gtk_container_set_border_width(GTK_CONTAINER(rbox), 6);
            gtk_box_pack_start(GTK_BOX(rbox), gtk_image_new_from_icon_name("folder-remote-symbolic", GTK_ICON_SIZE_MENU),
                               FALSE, FALSE, 0);
            GtkWidget *ul = gtk_label_new(*s);
            gtk_label_set_xalign(GTK_LABEL(ul), 0);
            gtk_label_set_ellipsize(GTK_LABEL(ul), PANGO_ELLIPSIZE_MIDDLE);
            gtk_box_pack_start(GTK_BOX(rbox), ul, TRUE, TRUE, 0);
            gtk_container_add(GTK_CONTAINER(row), rbox);
            g_object_set_data_full(G_OBJECT(row), "uri", g_strdup(*s), g_free);
            gtk_container_add(GTK_CONTAINER(list), row);
        }
        g_signal_connect(list, "row-activated", G_CALLBACK(recent_activated), c);
        gtk_box_pack_start(GTK_BOX(box), rl, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(box), list, FALSE, FALSE, 0);
    }
    gtk_box_pack_start(GTK_BOX(box), c->status, FALSE, FALSE, 0);
    gtk_container_add(GTK_CONTAINER(gtk_dialog_get_content_area(GTK_DIALOG(c->dialog))), box);
    g_signal_connect(c->dialog, "response", G_CALLBACK(response), c);
    gtk_widget_show_all(c->dialog);
    gtk_widget_grab_focus(c->entry);
}
