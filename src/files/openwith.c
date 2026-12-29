// Opening files: with the default app, with another app (and making it the default), and Open in Terminal.
#include "files.h"
#include "../settings/app-preferences.h"
#include <gio/gdesktopappinfo.h>

static GAppLaunchContext *launch_context(GtkWindow *parent) {
    GdkDisplay *display = parent ? gtk_widget_get_display(GTK_WIDGET(parent)) : gdk_display_get_default();
    GdkAppLaunchContext *ctx = gdk_display_get_app_launch_context(display);
    gdk_app_launch_context_set_timestamp(ctx, gtk_get_current_event_time());
    /* An app opened from Files may outlive the AppImage and its private GTK modules. */
    if (g_getenv("STILLO_PORTABLE_ROOT")) {
        g_auto(GStrv) host = fg_host_environment();
        g_auto(GStrv) keys = g_listenv();
        for (int i = 0; keys[i]; i++) {
            const char *value = g_environ_getenv(host, keys[i]);
            if (!value) g_app_launch_context_unsetenv(G_APP_LAUNCH_CONTEXT(ctx), keys[i]);
            else if (g_strcmp0(value, g_getenv(keys[i])))
                g_app_launch_context_setenv(G_APP_LAUNCH_CONTEXT(ctx), keys[i], value);
        }
    }
    return G_APP_LAUNCH_CONTEXT(ctx);
}

static const char *type_of(GFile *file) {
    g_autoptr(GFileInfo) info = g_file_query_info(file, G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE, 0, NULL, NULL);
    const char *t = info ? g_file_info_get_content_type(info) : NULL;
    return t ? g_intern_string(t) : "application/octet-stream";
}

static void remember(GFile *file, GAppInfo *app) {
    g_autofree char *uri = g_file_get_uri(file);
    GtkRecentData data = {0};
    data.mime_type = (char *)type_of(file);
    data.app_name = (char *)g_get_application_name();
    data.app_exec = g_strdup_printf("%s %%u", app ? g_app_info_get_executable(app) : "xdg-open");
    gtk_recent_manager_add_full(gtk_recent_manager_get_default(), uri, &data);
    g_free(data.app_exec);
}

void openwith_launch(GtkWindow *parent, GList *files, GAppInfo *app) {
    if (!files || !app) return;
    g_autoptr(GAppLaunchContext) ctx = launch_context(parent);
    g_autoptr(GError) error = NULL;
    if (!g_app_info_launch(app, files, ctx, &error)) {
        ops_show_error(parent, "The app could not be started", error);
        return;
    }
    for (GList *l = files; l; l = l->next) remember(l->data, app);
}

void open_files(GtkWindow *parent, GList *files) {
    /* Files of one type go to one app together, so an image viewer gets the whole set. */
    GHashTable *groups = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, NULL);
    GList *keys = NULL;
    for (GList *l = files; l; l = l->next) {
        const char *type = type_of(l->data);
        GList *g = g_hash_table_lookup(groups, type);
        if (!g) keys = g_list_append(keys, (gpointer)type);
        g_hash_table_insert(groups, (gpointer)type, g_list_append(g, l->data));
    }
    for (GList *k = keys; k; k = k->next) {
        GList *g = g_hash_table_lookup(groups, k->data);
        g_autoptr(GAppInfo) app = g_app_info_get_default_for_type(k->data, !g_file_is_native(g->data));
        if (!app) app = g_app_info_get_default_for_type(k->data, FALSE);
        if (app) openwith_launch(parent, g, app);
        else openwith_choose(parent, g);
        g_list_free(g);
    }
    g_list_free(keys);
    g_hash_table_unref(groups);
}

GMenu *openwith_menu(GList *files) {
    GMenu *menu = g_menu_new();
    if (!files) return menu;
    const char *type = type_of(files->data);
    g_autoptr(GAppInfo) def = g_app_info_get_default_for_type(type, FALSE);
    GList *apps = g_app_info_get_recommended_for_type(type);
    GMenu *section = g_menu_new();
    int n = 0;
    for (GList *l = apps; l && n < 8; l = l->next) {
        GAppInfo *app = l->data;
        if (!g_app_info_should_show(app)) continue;
        const char *id = g_app_info_get_id(app);
        if (!id) continue;
        g_autofree char *label = def && g_app_info_equal(app, def)
                                     ? g_strdup_printf("%s (default)", g_app_info_get_display_name(app))
                                     : g_strdup(g_app_info_get_display_name(app));
        GMenuItem *item = g_menu_item_new(label, NULL);
        g_menu_item_set_action_and_target(item, "win.open-with", "s", id);
        GIcon *icon = g_app_info_get_icon(app);
        if (icon) g_menu_item_set_icon(item, icon);
        g_menu_append_item(section, item);
        g_object_unref(item);
        n++;
    }
    g_list_free_full(apps, g_object_unref);
    g_menu_append_section(menu, NULL, G_MENU_MODEL(section));
    g_object_unref(section);
    g_menu_append(menu, "Other App…", "win.open-with-other");
    return menu;
}

typedef struct {
    GList *files;
    GtkWindow *parent;
    GtkWidget *check;
    char *type;
} Choose;

static void chosen(GtkDialog *d, int response, gpointer data) {
    Choose *c = data;
    if (response == GTK_RESPONSE_OK) {
        GAppInfo *app = gtk_app_chooser_get_app_info(GTK_APP_CHOOSER(d));
        if (app) {
            if (gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(c->check))) {
                g_autoptr(GError) error = NULL;
                if (!g_app_info_set_as_default_for_type(app, c->type, &error))
                    ops_show_error(c->parent, "The default app could not be changed", error);
            } else {
                g_app_info_set_as_last_used_for_type(app, c->type, NULL);
            }
            openwith_launch(c->parent, c->files, app);
            g_object_unref(app);
        }
    }
    gtk_widget_destroy(GTK_WIDGET(d));
    g_list_free_full(c->files, g_object_unref);
    g_free(c->type);
    g_free(c);
}

void openwith_choose(GtkWindow *parent, GList *files) {
    if (!files) return;
    Choose *c = g_new0(Choose, 1);
    c->files = g_list_copy_deep(files, ref_copy, NULL);
    c->parent = parent;
    c->type = g_strdup(type_of(files->data));
    GtkWidget *d = gtk_app_chooser_dialog_new(parent, GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT, files->data);
    gtk_window_set_title(GTK_WINDOW(d), "Open With");
    GtkWidget *widget = gtk_app_chooser_dialog_get_widget(GTK_APP_CHOOSER_DIALOG(d));
    gtk_app_chooser_widget_set_show_fallback(GTK_APP_CHOOSER_WIDGET(widget), TRUE);
    gtk_app_chooser_widget_set_show_other(GTK_APP_CHOOSER_WIDGET(widget), TRUE);
    g_autofree char *desc = g_content_type_get_description(c->type);
    g_autofree char *label = g_strdup_printf("Always use for “%s” files", desc ? desc : c->type);
    c->check = gtk_check_button_new_with_label(label);
    gtk_widget_set_margin_start(c->check, 12);
    gtk_widget_set_margin_bottom(c->check, 6);
    gtk_box_pack_start(GTK_BOX(gtk_dialog_get_content_area(GTK_DIALOG(d))), c->check, FALSE, FALSE, 0);
    gtk_widget_show(c->check);
    g_signal_connect(d, "response", G_CALLBACK(chosen), c);
    gtk_widget_show(d);
}

void open_in_terminal(GtkWindow *parent, GFile *dir) {
    g_autofree char *path = g_file_get_path(dir);
    if (!path) {
        g_autoptr(GError) e = g_error_new(G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                                          "This location has no local path a terminal can open.");
        ops_show_error(parent, "The terminal could not be opened here", e);
        return;
    }
    const char *term = files_terminal();
    g_autoptr(GError) error = NULL;
    g_auto(GStrv) env = fg_host_environment();
    char *argv[] = {(char *)term, g_str_equal(term, "stillo-terminal") ? "--working-directory" : NULL, path, NULL};
    if (!g_spawn_async(path, argv, env, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, &error))
        ops_show_error(parent, "The terminal could not be opened", error);
}
