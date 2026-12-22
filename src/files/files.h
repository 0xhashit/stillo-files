// Stillo Files: a file manager for Stillo. GTK 3 and GIO, so GVfs locations (smb://, sftp://, mtp://, trash:///,
// recent:///, network:///) work like local folders.
#pragma once
#include <gio/gio.h>
#include <gtk/gtk.h>

#define FILES_APP_ID "org.stillo.Files"

/* for g_list_copy_deep */
static inline gpointer ref_copy(gconstpointer src, gpointer data) {
    (void)data;
    return g_object_ref((gpointer)src);
}

/* What the views show: one row per file. */
enum {
    COL_FILE,     /* GFile */
    COL_INFO,     /* GFileInfo */
    COL_NAME,     /* display name */
    COL_GICON,    /* GIcon */
    COL_SIZE,     /* gint64, -1 for folders */
    COL_MTIME,    /* gint64 seconds */
    COL_IS_DIR,   /* gboolean */
    COL_SORT,     /* collation key of the name */
    COL_KIND,     /* "PNG image" */
    COL_WHERE,    /* parent folder, for search results, Recent and Starred */
    COL_DIM,      /* gboolean: hidden or cut */
    N_COLS
};

typedef enum { VIEW_GRID, VIEW_LIST, VIEW_COLUMNS } ViewMode;
typedef enum { SORT_NAME, SORT_SIZE, SORT_MTIME, SORT_KIND } SortKey;

/* ---- dir.c: one folder (or a virtual list: search, recent, starred) as a GtkListStore ---- */
typedef struct Dir Dir;
typedef void (*DirDoneFn)(Dir *dir, const GError *error, gpointer data);
Dir *dir_new(GFile *location, gboolean show_hidden);
Dir *dir_new_virtual(const char *kind);    /* "recent", "starred" or "search" */
void dir_load(Dir *dir, DirDoneFn done, gpointer data);
void dir_free(Dir *dir);
GtkListStore *dir_store(Dir *dir);
GFile *dir_location(Dir *dir);
const char *dir_virtual(Dir *dir);         /* NULL for a real folder */
gboolean dir_loading(Dir *dir);
gboolean dir_find(Dir *dir, GFile *file, GtkTreeIter *iter);
void dir_add_info(Dir *dir, GFile *file, GFileInfo *info);
void dir_clear(Dir *dir);
void dir_set_sort(Dir *dir, SortKey key, gboolean descending);
void dir_files_changed(GList *files); /* after our own operations: refresh rows in folders without change events */
void dir_refresh_row(Dir *dir, GFile *file);
void dir_set_cut(Dir *dir, GList *files); /* dims files that were cut */
const char *dir_query_attributes(void);
char *format_size(gint64 size);
char *format_date(gint64 seconds);
char *file_kind(GFileInfo *info);

/* ---- thumbs.c: bounded thumbnail cache with a small worker pool ---- */
typedef void (*ThumbReadyFn)(GFile *file, gpointer data);
void thumbs_init(ThumbReadyFn ready, gpointer data);
GdkPixbuf *thumbs_lookup(GFile *file, GFileInfo *info); /* borrowed; NULL queues a thumbnail when it can make one */
gboolean thumbs_can(GFileInfo *info);

/* ---- icons.c: drawing icons and thumbnails into the views ---- */
cairo_surface_t *icon_surface(GtkWidget *widget, GFile *file, GFileInfo *info, GIcon *icon, int size, gboolean thumbs);

/* ---- starred.c ---- */
gboolean starred_has(GFile *file);
void starred_set(GFile *file, gboolean on);
GList *starred_list(void); /* GFile list, caller frees */
void starred_rename(GFile *from, GFile *to);

/* ---- bookmarks.c: ~/.config/gtk-3.0/bookmarks, shared with GTK's file chooser ---- */
typedef struct { GFile *file; char *label; } Bookmark;
GPtrArray *bookmarks_load(void);
void bookmarks_add(GFile *file);
void bookmarks_remove(GFile *file);
void bookmarks_rename(GFile *file, const char *label);
gboolean bookmarks_has(GFile *file);
void bookmarks_move(GFile *file, int position);
GFileMonitor *bookmarks_monitor(void);

/* ---- ops.c: copy, move, trash, delete, rename with progress and undo ---- */
typedef enum { OP_COPY, OP_MOVE, OP_LINK, OP_TRASH, OP_DELETE, OP_RESTORE, OP_RENAME, OP_MKDIR, OP_MKFILE,
               OP_EMPTY_TRASH, OP_COMPRESS, OP_EXTRACT, OP_BATCH_RENAME, OP_DUPLICATE } OpKind;
typedef void (*OpDoneFn)(GList *created, gpointer data); /* created: GFile list, borrowed */
void ops_init(GtkApplication *app);
void ops_copy(GtkWindow *parent, GList *files, GFile *dest_dir, OpKind kind, OpDoneFn done, gpointer data);
void ops_trash(GtkWindow *parent, GList *files);
void ops_delete(GtkWindow *parent, GList *files); /* asks first */
void ops_restore(GtkWindow *parent, GList *trashed);
void ops_empty_trash(GtkWindow *parent);
gboolean ops_rename(GtkWindow *parent, GFile *file, const char *name, GFile **renamed);
void ops_batch_rename(GtkWindow *parent, GList *files, GList *names);
GFile *ops_mkdir(GtkWindow *parent, GFile *dir, const char *name);
GFile *ops_mkfile(GtkWindow *parent, GFile *dir, const char *name, GFile *template_file);
void ops_compress(GtkWindow *parent, GList *files, GFile *archive, const char *format, OpDoneFn done, gpointer data);
void ops_extract(GtkWindow *parent, GList *archives, GFile *dest_dir, OpDoneFn done, gpointer data);
gboolean ops_can_undo(void);
gboolean ops_can_redo(void);
const char *ops_undo_label(void);
const char *ops_redo_label(void);
void ops_undo(GtkWindow *parent);
void ops_redo(GtkWindow *parent);
GtkWidget *ops_button_new(void); /* the progress button in the title bar */
GFile *ops_unique_name(GFile *dir, const char *name, gboolean is_dir);
void ops_show_error(GtkWindow *parent, const char *title, const GError *error);

/* ---- archive.c (libarchive) ---- */
gboolean archive_is_archive(GFileInfo *info, GFile *file);
gboolean archive_extract(GFile *archive, GFile *dest_dir, GFile **out_root, GCancellable *cancel,
                         void (*progress)(gint64 done, gint64 total, gpointer), gpointer pdata, GError **error);
gboolean archive_create(GList *files, GFile *archive, const char *format, GCancellable *cancel,
                        void (*progress)(gint64 done, gint64 total, gpointer), gpointer pdata, GError **error);

/* ---- clipboard (window.c) ---- */
void clipboard_put(GtkWidget *widget, GList *files, gboolean cut);

/* ---- preview.c: Quick Look with Space ---- */
typedef struct FilesWindow FilesWindow;
void preview_toggle(FilesWindow *win);
void preview_follow(FilesWindow *win); /* the selection moved while the preview is open */
gboolean preview_is_open(FilesWindow *win);
void preview_close(FilesWindow *win);
GtkWidget *preview_pane_new(void);            /* the preview column of the column view */
void preview_pane_show(GtkWidget *pane, GFile *file, GFileInfo *info);

/* ---- props.c ---- */
void props_show(GtkWindow *parent, GList *files);

/* ---- rename.c ---- */
void rename_batch_show(GtkWindow *parent, GList *files);

/* ---- search.c: a bounded crawl, no indexer ---- */
typedef struct Search Search;
typedef void (*SearchHitFn)(GFile *file, GFileInfo *info, gpointer data);
typedef void (*SearchDoneFn)(gboolean truncated, gpointer data);
Search *search_start(GFile *root, const char *query, gboolean hidden, SearchHitFn hit, SearchDoneFn done,
                     gpointer data);
void search_cancel(Search *search);
gboolean search_index_enabled(void);
void search_index_update(void); /* builds or refreshes the optional index, or removes it when turned off */

/* ---- connect.c: Connect to Server, mounting ---- */
void connect_dialog_show(GtkWindow *parent, void (*opened)(GFile *, gpointer), gpointer data);
void mount_location(GtkWindow *parent, GFile *location, void (*done)(GFile *, const GError *, gpointer),
                    gpointer data);

/* ---- openwith.c ---- */
GMenu *openwith_menu(GList *files);
void openwith_launch(GtkWindow *parent, GList *files, GAppInfo *app);
void openwith_choose(GtkWindow *parent, GList *files);
void open_files(GtkWindow *parent, GList *files);
void open_in_terminal(GtkWindow *parent, GFile *dir);

/* ---- sidebar.c ---- */
typedef void (*SidebarOpenFn)(GFile *location, const char *virtual_kind, gboolean new_tab, gpointer data);
GtkWidget *sidebar_new(GtkWindow *window, SidebarOpenFn open, gpointer data);
void sidebar_select(GtkWidget *sidebar, GFile *location, const char *virtual_kind);
void sidebar_drop_files(GtkWidget *sidebar);

/* ---- style.c ---- */
void style_install(void);
gboolean style_dark(void);
void style_accent(GdkRGBA *color);

/* ---- window.c ---- */
FilesWindow *files_window_new(GtkApplication *app, GFile *location);
void files_window_open(FilesWindow *win, GFile *location, gboolean new_tab);
void files_window_select(FilesWindow *win, GList *files);
void files_window_present(FilesWindow *win, const char *startup_id);
GtkWindow *files_window_gtk(FilesWindow *win);
GList *files_window_selection(FilesWindow *win, GList **infos); /* GFile list, caller frees both with g_object_unref */
FilesWindow *files_window_for(GtkWidget *widget);
void files_window_thumb_ready(GFile *file);
GFile *files_window_location(FilesWindow *win);
void files_window_reload_all(void);

/* ---- main.c ---- */
gboolean files_is_default(void);
void files_set_default(gboolean on);
const char *files_terminal(void);
GSettings *files_settings(void);
