// The window's own parts, shared by window.c (window, tabs, title bar, actions) and view.c (the three views).
#pragma once
#include "files.h"

typedef struct Tab Tab;

typedef struct {
    Tab *tab;
    Dir *dir;
    GtkWidget *sw, *tree;
} Column;

struct Tab {
    FilesWindow *win;
    GFile *location;
    char *virtual_kind;          /* "recent", "starred" or NULL */
    Dir *dir;                    /* the folder (or virtual list) */
    Dir *search_dir;             /* results while searching */
    Search *search;
    char *query;
    gboolean search_truncated, search_running;
    GList *back, *forward;       /* Loc */
    ViewMode mode;
    GtkWidget *page, *stack, *banner, *banner_label, *banner_button, *empty, *empty_title, *empty_detail;
    GtkWidget *grid, *grid_sw, *list, *list_sw, *columns_sw, *columns_box, *col_preview;
    GtkTreeViewColumn *where_column, *size_column, *kind_column, *date_column, *name_column;
    GPtrArray *cols;             /* Column */
    GtkWidget *active;           /* the view with the selection */
    GtkWidget *tab_button, *tab_label;
    GList *pending_select;       /* GFile: select once they show up */
    GError *error;
    guint search_timeout;
    char *typeahead;
    guint typeahead_timeout;
    gint64 drag_press_time;
    GtkTreePath *click_path;     /* last primary click, for double-click detection */
    GtkWidget *click_view;
    guint32 click_time;
    int click_x, click_y;
    GtkTreePath *press_path;     /* pressed on a selected item: select only it on release unless dragged */
    gboolean dragging;
    int press_x, press_y;
    gboolean hover_spring;
    guint spring_timeout;
    GtkTreePath *spring_path;
};

typedef struct {
    GFile *location;
    char *virtual_kind;
} Loc;

struct FilesWindow {
    GtkWidget *window, *header, *back, *forward, *path_stack, *path_bar, *location_entry;
    GtkWidget *view_buttons[3], *search_button, *search_entry, *search_revealer, *menu_button;
    GtkWidget *sidebar, *paned, *tab_revealer, *tab_box, *pages, *overlay, *status_label, *status_free, *zoom;
    GtkWidget *ops;
    GPtrArray *tabs;
    Tab *current;
    int grid_size, list_size;
    gboolean show_hidden, updating_view_buttons;
    SortKey sort_key;
    gboolean sort_desc;
    GCancellable *free_cancel;
    GList *cut_files;
};

/* view.c */
void view_build(Tab *tab);
void view_attach(Tab *tab);           /* puts the shown Dir's store into the current view */
void view_set_mode(Tab *tab, ViewMode mode);
void view_columns_reset(Tab *tab);     /* rebuilds the column view for tab->location */
GtkTreeModel *view_model(GtkWidget *view);
GList *view_selected_paths(GtkWidget *view);
void view_select_files(Tab *tab, GList *files);
void view_select_all(Tab *tab, gboolean invert);
void view_unselect(Tab *tab);
gboolean view_cell_rect(GtkWidget *view, GtkTreePath *path, GdkRectangle *rect);
void view_set_grid_size(Tab *tab, int size);
void view_refresh_file(Tab *tab, GFile *file);
void view_focus(Tab *tab);
void view_scroll_to_cursor(Tab *tab);

/* window.c */
Dir *tab_shown(Tab *tab);
GList *tab_selection(Tab *tab, GList **infos);
GFile *tab_folder(Tab *tab);           /* where new and pasted files go, or NULL */
void tab_navigate(Tab *tab, GFile *location, const char *virtual_kind, gboolean record);
void tab_selection_changed(Tab *tab);
void tab_activate(Tab *tab, GList *files, GList *infos, int how); /* how: 0 here, 1 new tab, 2 new window */
void tab_context_menu(Tab *tab, GtkWidget *view, GdkEventButton *event, gboolean on_item);
void tab_drop(Tab *tab, GFile *target_dir, GList *files, GdkDragAction action);
GdkDragAction tab_drop_action(GFile *target_dir, GList *files, GdkDragContext *ctx);
void tab_start_rename(Tab *tab);
void tab_update_status(Tab *tab);
void window_new_tab(FilesWindow *win, GFile *location, const char *virtual_kind);
void window_switch_to(FilesWindow *win, Tab *tab);
GtkWidget *files_window_overlay(FilesWindow *win);
GList *uris_to_files(char **uris);
