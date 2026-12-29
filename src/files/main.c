// stillo-files: the app, its command line, and org.freedesktop.FileManager1 (the "Show in folder" interface that
// browsers, portals and Electron apps call). An open window that already shows the folder is brought to the front
// and the items are selected there.
#include "window.h"
#include "../settings/app-preferences.h"
#include <gio/gdesktopappinfo.h>
#include <glib/gstdio.h>
#include <string.h>

#define DESKTOP_ID FILES_APP_ID ".desktop"

static GSettings *settings;
static guint fm1_owner;

GSettings *files_settings(void) { return settings; }

const char *files_terminal(void) {
    static char *term;
    g_free(term);
    term = g_settings_get_string(settings, "terminal");
    if (*term) return term;
    g_free(term);
    term = NULL;
    static const char *const known[] = {"stillo-terminal", "xdg-terminal-exec", "kgx", "gnome-terminal", "konsole",
                                        "alacritty", "kitty", "foot", "xterm", NULL};
    for (int i = 0; known[i]; i++) {
        g_autofree char *p = g_find_program_in_path(known[i]);
        if (p) return known[i];
    }
    return "xterm";
}

/* ---- being the default file manager ---- */
gboolean files_is_default(void) {
    g_autoptr(GAppInfo) app = g_app_info_get_default_for_type("inode/directory", FALSE);
    return app && g_strcmp0(g_app_info_get_id(app), DESKTOP_ID) == 0;
}

static char *user_service_path(void) {
    return g_build_filename(g_get_user_data_dir(), "dbus-1", "services", "org.freedesktop.FileManager1.service", NULL);
}

static void reload_bus(void) {
    g_autoptr(GDBusConnection) bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    if (bus)
        g_dbus_connection_call_sync(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                                    "ReloadConfig", NULL, NULL, G_DBUS_CALL_FLAGS_NONE, 2000, NULL, NULL);
}

/* The FileManager1 service file of the user takes precedence over the system ones (Nautilus ships one), so "Show
 * in folder" starts Stillo Files when no window is open. It is written only while Stillo Files is the default for
 * folders, and removed again when another app becomes the default. */
static void sync_service(void) {
    g_autofree char *path = user_service_path();
    g_autofree char *old = NULL;
    g_file_get_contents(path, &old, NULL, NULL);
    gboolean ours = old && strstr(old, "stillo-files") != NULL;
    if (files_is_default()) {
        g_autofree char *exe = g_find_program_in_path("stillo-files");
        g_autofree char *text = g_strdup_printf("# Written by stillo-files while it is the default file manager.\n"
                                                "[D-BUS Service]\nName=org.freedesktop.FileManager1\n"
                                                "Exec=%s --gapplication-service\n",
                                                exe ? exe : "/usr/bin/stillo-files");
        if (g_strcmp0(old, text) != 0 && (!old || ours)) {
            g_autofree char *dir = g_path_get_dirname(path);
            g_mkdir_with_parents(dir, 0700);
            g_file_set_contents(path, text, -1, NULL);
            reload_bus();
        }
    } else if (ours) {
        g_unlink(path);
        reload_bus();
    }
}

/* --set-default remembers the file manager it replaced, so --unset-default (or Settings) can hand folders back to
 * it instead of to whatever the system lists first, which on Stillo is Stillo Files again. */
void files_set_default(gboolean on) {
    g_autoptr(GDesktopAppInfo) app = g_desktop_app_info_new(DESKTOP_ID);
    if (on && !app) {
        g_printerr("stillo-files: %s is not installed, so it cannot become the default.\n", DESKTOP_ID);
    } else if (on) {
        g_autoptr(GAppInfo) old = g_app_info_get_default_for_type("inode/directory", FALSE);
        if (old && g_strcmp0(g_app_info_get_id(old), DESKTOP_ID) != 0)
            g_settings_set_string(settings, "previous-file-manager", g_app_info_get_id(old));
        g_app_info_set_as_default_for_type(G_APP_INFO(app), "inode/directory", NULL);
        g_app_info_set_as_default_for_type(G_APP_INFO(app), "application/x-gnome-saved-search", NULL);
    } else if (files_is_default()) {
        g_autofree char *prev = g_settings_get_string(settings, "previous-file-manager");
        g_autoptr(GDesktopAppInfo) back = prev && *prev ? g_desktop_app_info_new(prev) : NULL;
        g_app_info_reset_type_associations("inode/directory");
        g_app_info_reset_type_associations("application/x-gnome-saved-search");
        if (!back && files_is_default()) {
            /* still us through the system list: take the first other app that opens folders */
            GList *apps = g_app_info_get_all_for_type("inode/directory");
            for (GList *l = apps; l && !back; l = l->next)
                if (g_strcmp0(g_app_info_get_id(l->data), DESKTOP_ID) != 0 && G_IS_DESKTOP_APP_INFO(l->data))
                    back = g_object_ref(l->data);
            g_list_free_full(apps, g_object_unref);
        }
        if (back) g_app_info_set_as_default_for_type(G_APP_INFO(back), "inode/directory", NULL);
    }
    sync_service();
}

/* ---- org.freedesktop.FileManager1 ---- */
static const char fm1_xml[] =
    "<node><interface name='org.freedesktop.FileManager1'>"
    "<method name='ShowFolders'><arg type='as' name='URIs' direction='in'/><arg type='s' name='StartupId' direction='in'/></method>"
    "<method name='ShowItems'><arg type='as' name='URIs' direction='in'/><arg type='s' name='StartupId' direction='in'/></method>"
    "<method name='ShowItemProperties'><arg type='as' name='URIs' direction='in'/><arg type='s' name='StartupId' direction='in'/></method>"
    "</interface></node>";

static FilesWindow *window_showing(GtkApplication *app, GFile *folder) {
    /* A window whose current tab shows the folder first, then any tab of any window. */
    GList *wins = gtk_application_get_windows(app);
    for (int pass = 0; pass < 2; pass++) {
        for (GList *l = wins; l; l = l->next) {
            FilesWindow *win = files_window_for(l->data);
            if (!win) continue;
            for (guint i = 0; i < win->tabs->len; i++) {
                Tab *t = win->tabs->pdata[i];
                if (pass == 0 && t != win->current) continue;
                if (t->location && !t->virtual_kind && !t->query && g_file_equal(t->location, folder)) {
                    if (t != win->current) window_switch_to(win, t);
                    return win;
                }
            }
        }
    }
    return NULL;
}

static FilesWindow *show_folder(GtkApplication *app, GFile *folder, GList *select, const char *startup_id) {
    FilesWindow *win = window_showing(app, folder);
    if (!win) {
        win = files_window_new(app, folder);
    }
    if (select) files_window_select(win, select);
    files_window_present(win, startup_id);
    return win;
}

static void show_items(GtkApplication *app, const char *const *uris, const char *startup_id, gboolean folders) {
    GHashTable *groups = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    GList *order = NULL;
    for (const char *const *u = uris; u && *u; u++) {
        GFile *f = g_file_new_for_commandline_arg(*u);
        GFile *parent = folders ? g_object_ref(f) : g_file_get_parent(f);
        if (!parent) parent = g_object_ref(f);
        char *key = g_file_get_uri(parent);
        GList *items = g_hash_table_lookup(groups, key);
        if (!g_hash_table_contains(groups, key)) order = g_list_append(order, g_strdup(key));
        if (!folders) items = g_list_append(items, g_object_ref(f));
        g_hash_table_replace(groups, key, items);
        g_object_unref(parent);
        g_object_unref(f);
    }
    for (GList *o = order; o; o = o->next) {
        GList *items = g_hash_table_lookup(groups, o->data);
        g_autoptr(GFile) folder = g_file_new_for_uri(o->data);
        show_folder(app, folder, items, startup_id);
        g_list_free_full(items, g_object_unref);
    }
    g_list_free_full(order, g_free);
    g_hash_table_unref(groups);
}

static void fm1_call(GDBusConnection *c, const char *sender, const char *path, const char *iface, const char *method,
                     GVariant *params, GDBusMethodInvocation *inv, gpointer data) {
    (void)c;
    (void)sender;
    (void)path;
    (void)iface;
    GtkApplication *app = data;
    g_autofree const char **uris = NULL;
    const char *startup_id = NULL;
    g_variant_get(params, "(^a&s&s)", &uris, &startup_id);
    if (g_str_equal(method, "ShowFolders")) {
        show_items(app, uris, startup_id, TRUE);
    } else if (g_str_equal(method, "ShowItems")) {
        show_items(app, uris, startup_id, FALSE);
    } else {
        GList *files = NULL;
        for (const char **u = uris; u && *u; u++) files = g_list_append(files, g_file_new_for_commandline_arg(*u));
        GtkWindow *parent = gtk_application_get_active_window(app);
        props_show(parent, files);
        g_list_free_full(files, g_object_unref);
    }
    g_dbus_method_invocation_return_value(inv, NULL);
}

static const GDBusInterfaceVTable fm1_vtable = {fm1_call, NULL, NULL, {0}};

static gboolean dbus_register(GApplication *gapp, GDBusConnection *conn, const char *path, GError **error) {
    (void)path;
    g_autoptr(GDBusNodeInfo) node = g_dbus_node_info_new_for_xml(fm1_xml, error);
    if (!node) return FALSE;
    if (!g_dbus_connection_register_object(conn, "/org/freedesktop/FileManager1", node->interfaces[0], &fm1_vtable,
                                           gapp, NULL, error))
        return FALSE;
    /* Take the name from another file manager only while we are the default, so installing Stillo Files
     * changes nothing until it is chosen. Started for the name (D-Bus activation), we claim it either way. */
    GBusNameOwnerFlags flags = G_BUS_NAME_OWNER_FLAGS_ALLOW_REPLACEMENT;
    if (files_is_default() || (g_application_get_flags(gapp) & G_APPLICATION_IS_SERVICE))
        flags |= G_BUS_NAME_OWNER_FLAGS_REPLACE;
    fm1_owner = g_bus_own_name_on_connection(conn, "org.freedesktop.FileManager1", flags, NULL, NULL, NULL, NULL);
    return TRUE;
}

static void dbus_unregister(GApplication *gapp, GDBusConnection *conn, const char *path) {
    (void)gapp;
    (void)conn;
    (void)path;
    if (fm1_owner) g_bus_unown_name(fm1_owner);
    fm1_owner = 0;
}

/* ---- the app ---- */
static void thumb_ready(GFile *file, gpointer data) {
    (void)data;
    files_window_thumb_ready(file);
}

static void startup(GApplication *app, gpointer data) {
    (void)data;
    g_set_application_name("Files");
    gtk_icon_theme_add_resource_path(gtk_icon_theme_get_default(), "/org/stillo/app/icons");
    gtk_window_set_default_icon_name("org.stillo.Files");
    style_install();
    // Our own icons (the column-view symbol). STILLO_FILES_DATADIR points at the source tree while testing.
    const char *datadir = g_getenv("STILLO_FILES_DATADIR");
    g_autofree char *icons = g_build_filename(datadir && *datadir ? datadir : FILES_DATADIR, "icons", NULL);
    gtk_icon_theme_append_search_path(gtk_icon_theme_get_default(), icons);
    g_signal_connect_swapped(settings, "changed::search-index", G_CALLBACK(search_index_update), NULL);
    search_index_update();
    thumbs_init(thumb_ready, NULL);
    ops_init(GTK_APPLICATION(app));
    struct { const char *action; const char *accels[4]; } keys[] = {
        {"win.new-window", {"<Primary>n", NULL}},
        {"win.new-tab", {"<Primary>t", NULL}},
        {"win.close-tab", {"<Primary>w", NULL}},
        {"win.close", {"<Primary>q", NULL}},
        {"win.next-tab", {"<Primary>Page_Down", "<Primary>Tab", NULL}},
        {"win.prev-tab", {"<Primary>Page_Up", "<Primary><Shift>Tab", NULL}},
        {"win.back", {"<Alt>Left", "<Primary>bracketleft", NULL}},
        {"win.forward", {"<Alt>Right", "<Primary>bracketright", NULL}},
        {"win.up", {"<Alt>Up", "<Primary>Up", NULL}},
        {"win.open", {"<Alt>Down", "<Primary>Down", "<Primary>o", NULL}},
        {"win.home", {"<Alt>Home", "<Primary><Shift>h", NULL}},
        {"win.reload", {"<Primary>r", "F5", NULL}},
        {"win.location", {"<Primary>l", NULL}},
        {"win.search", {"<Primary>f", NULL}},
        {"win.view::grid", {"<Primary>1", NULL}},
        {"win.view::list", {"<Primary>2", NULL}},
        {"win.view::columns", {"<Primary>3", NULL}},
        {"win.show-hidden", {"<Primary>h", "<Primary><Shift>period", NULL}},
        {"win.zoom-in", {"<Primary>plus", "<Primary>equal", "<Primary>KP_Add", NULL}},
        {"win.zoom-out", {"<Primary>minus", "<Primary>KP_Subtract", NULL}},
        {"win.zoom-reset", {"<Primary>0", NULL}},
        {"win.cut", {"<Primary>x", NULL}},
        {"win.copy", {"<Primary>c", NULL}},
        {"win.paste", {"<Primary>v", NULL}},
        {"win.duplicate", {"<Primary><Shift>d", NULL}},
        {"win.make-link", {"<Primary>m", NULL}},
        {"win.rename", {"F2", NULL}},
        {"win.trash", {"Delete", "KP_Delete", NULL}},
        {"win.delete", {"<Shift>Delete", NULL}},
        {"win.new-folder", {"<Primary><Shift>n", NULL}},
        {"win.select-all", {"<Primary>a", NULL}},
        {"win.invert-selection", {"<Primary><Shift>i", NULL}},
        {"win.undo", {"<Primary>z", NULL}},
        {"win.redo", {"<Primary><Shift>z", "<Primary>y", NULL}},
        {"win.bookmark", {"<Primary>d", NULL}},
        {"win.properties", {"<Primary>i", "<Alt>Return", NULL}},
        {"win.terminal", {"<Primary><Alt>t", NULL}},
        {"win.sidebar", {"F9", NULL}},
    };
    for (guint i = 0; i < G_N_ELEMENTS(keys); i++)
        gtk_application_set_accels_for_action(GTK_APPLICATION(app), keys[i].action, keys[i].accels);
    sync_service();
}

static FilesWindow *any_window(GApplication *app) {
    GtkWindow *w = gtk_application_get_active_window(GTK_APPLICATION(app));
    return w ? files_window_for(GTK_WIDGET(w)) : NULL;
}

static void activate(GApplication *app, gpointer data) {
    (void)data;
    FilesWindow *win = any_window(app);
    if (!win) {
        g_autoptr(GFile) home = g_file_new_for_path(g_get_home_dir());
        win = files_window_new(GTK_APPLICATION(app), home);
    }
    files_window_present(win, NULL);
}

static void open_paths(GApplication *app, GFile **files, int n, gboolean select, gboolean new_window) {
    if (select) {
        GPtrArray *uris = g_ptr_array_new_with_free_func(g_free);
        for (int i = 0; i < n; i++) g_ptr_array_add(uris, g_file_get_uri(files[i]));
        g_ptr_array_add(uris, NULL);
        show_items(GTK_APPLICATION(app), (const char *const *)uris->pdata, NULL, FALSE);
        g_ptr_array_unref(uris);
        return;
    }
    for (int i = 0; i < n; i++) {
        GFileType type = g_file_query_file_type(files[i], G_FILE_QUERY_INFO_NONE, NULL);
        if (type != G_FILE_TYPE_DIRECTORY && type != G_FILE_TYPE_UNKNOWN && type != G_FILE_TYPE_MOUNTABLE) {
            /* a file: show it selected in its folder */
            g_autofree char *uri = g_file_get_uri(files[i]);
            const char *one[] = {uri, NULL};
            show_items(GTK_APPLICATION(app), one, NULL, FALSE);
            continue;
        }
        FilesWindow *win = new_window ? NULL : window_showing(GTK_APPLICATION(app), files[i]);
        if (!win) win = files_window_new(GTK_APPLICATION(app), files[i]);
        files_window_present(win, NULL);
    }
}

static void app_open(GApplication *app, GFile **files, int n, const char *hint, gpointer data) {
    (void)hint;
    (void)data;
    open_paths(app, files, n, FALSE, FALSE);
}

static int command_line(GApplication *app, GApplicationCommandLine *cl, gpointer data) {
    (void)data;
    GVariantDict *opts = g_application_command_line_get_options_dict(cl);
    gboolean select = g_variant_dict_contains(opts, "select");
    gboolean new_window = g_variant_dict_contains(opts, "new-window");
    int argc;
    g_auto(GStrv) argv = g_application_command_line_get_arguments(cl, &argc);
    GPtrArray *files = g_ptr_array_new_with_free_func(g_object_unref);
    for (int i = 1; i < argc; i++) g_ptr_array_add(files, g_application_command_line_create_file_for_arg(cl, argv[i]));
    if (files->len) {
        open_paths(app, (GFile **)files->pdata, (int)files->len, select, new_window);
    } else if (new_window) {
        g_autoptr(GFile) home = g_file_new_for_path(g_get_home_dir());
        files_window_present(files_window_new(GTK_APPLICATION(app), home), NULL);
    } else {
        g_application_activate(app);
    }
    g_ptr_array_unref(files);
    return 0;
}

static int local_options(GApplication *app, GVariantDict *opts, gpointer data) {
    (void)app;
    (void)data;
    if (g_variant_dict_contains(opts, "version")) {
        g_print("stillo-files %s\n", STILLO_FILES_VERSION);
        return 0;
    }
    if (g_variant_dict_contains(opts, "set-default") || g_variant_dict_contains(opts, "unset-default") ||
        g_variant_dict_contains(opts, "sync-default")) {
        if (g_variant_dict_contains(opts, "set-default")) files_set_default(TRUE);
        else if (g_variant_dict_contains(opts, "unset-default")) files_set_default(FALSE);
        else sync_service();
        g_print("%s\n", files_is_default() ? "Stillo Files is the default file manager."
                                           : "Stillo Files is not the default file manager.");
        return 0;
    }
    if (g_variant_dict_contains(opts, "quit")) {
        if (g_application_register(app, NULL, NULL) && g_application_get_is_remote(app))
            g_action_group_activate_action(G_ACTION_GROUP(app), "quit", NULL);
        return 0;
    }
    return -1;
}

static void quit_activated(GSimpleAction *a, GVariant *p, gpointer app) {
    (void)a;
    (void)p;
    g_application_quit(app);
}

typedef struct {
    GtkApplicationClass parent_class;
} FilesAppClass;
typedef struct {
    GtkApplication parent;
} FilesApp;
G_DEFINE_TYPE(FilesApp, files_app, GTK_TYPE_APPLICATION)
static void files_app_init(FilesApp *self) { (void)self; }
static void files_app_class_init(FilesAppClass *klass) {
    GApplicationClass *ac = G_APPLICATION_CLASS(klass);
    ac->dbus_register = dbus_register;
    ac->dbus_unregister = dbus_unregister;
}

int main(int argc, char **argv) {
    settings = fg_app_settings("org.stillo.files");
    if (!settings) return 1;
    GApplication *app = g_object_new(files_app_get_type(), "application-id", FILES_APP_ID, "flags",
                                     G_APPLICATION_HANDLES_OPEN | G_APPLICATION_HANDLES_COMMAND_LINE, NULL);
    const GOptionEntry options[] = {
        {"new-window", 'w', 0, G_OPTION_ARG_NONE, NULL, "Open a new window", NULL},
        {"select", 's', 0, G_OPTION_ARG_NONE, NULL, "Show the given files selected in their folders", NULL},
        {"set-default", 0, 0, G_OPTION_ARG_NONE, NULL, "Make Stillo Files the default file manager", NULL},
        {"unset-default", 0, 0, G_OPTION_ARG_NONE, NULL, "Stop being the default file manager", NULL},
        {"sync-default", 0, 0, G_OPTION_ARG_NONE, NULL, "Update the Show in Folder service to match the default", NULL},
        {"quit", 'q', 0, G_OPTION_ARG_NONE, NULL, "Close all windows", NULL},
        {"version", 0, 0, G_OPTION_ARG_NONE, NULL, "Print the version", NULL},
        {NULL, 0, 0, 0, NULL, NULL, NULL},
    };
    g_application_add_main_option_entries(app, options);
    g_application_set_option_context_parameter_string(app, "[FOLDER or FILE…]");
    g_signal_connect(app, "handle-local-options", G_CALLBACK(local_options), NULL);
    g_signal_connect(app, "startup", G_CALLBACK(startup), NULL);
    g_signal_connect(app, "activate", G_CALLBACK(activate), NULL);
    g_signal_connect(app, "open", G_CALLBACK(app_open), NULL);
    g_signal_connect(app, "command-line", G_CALLBACK(command_line), NULL);
    GSimpleAction *quit = g_simple_action_new("quit", NULL);
    g_signal_connect(quit, "activate", G_CALLBACK(quit_activated), app);
    g_action_map_add_action(G_ACTION_MAP(app), G_ACTION(quit));
    g_object_unref(quit);
    g_application_set_inactivity_timeout(app, 10000);
    int status = g_application_run(app, argc, argv);
    g_object_unref(app);
    return status;
}
