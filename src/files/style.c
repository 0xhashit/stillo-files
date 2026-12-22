// Stillo Files' look on top of the Stillo GTK theme: a quiet grey sidebar with blue symbols, a white (or dark)
// content area, blue selections, a unified title bar. Colours are written out so the app looks the same under
// another GTK theme. Light and dark follow org.gnome.desktop.interface color-scheme.
#include "files.h"
#include "../core/palette.h"

static const char css[] =
"@define-color fs_bg %s;\n@define-color fs_side %s;\n@define-color fs_view %s;\n@define-color fs_ink %s;\n"
"@define-color fs_muted %s;\n@define-color fs_accent %s;\n@define-color fs_raised %s;\n@define-color fs_stripe %s;\n"
"@define-color fs_star %s;\n@define-color fs_on_accent %s;\n"
"window.stillo-files { background-color: @fs_view; color: @fs_ink; }\n"
"window.stillo-files headerbar.files-bar {\n"
"  min-height: 52px; padding: 0 10px; background-color: @fs_bg; background-image: none; border: none;\n"
"  box-shadow: inset 0 -1px alpha(@fs_ink, 0.10); }\n"
"window.stillo-files headerbar.files-bar button.flat-tool, window.stillo-files headerbar.files-bar menubutton.flat-tool > button,\n"
"window.stillo-files headerbar.files-bar button.ops-button {\n"
"  min-width: 32px; min-height: 30px; padding: 0 4px; border: none; border-radius: 7px; background: none;\n"
"  box-shadow: none; color: alpha(@fs_ink, 0.80); }\n"
"window.stillo-files headerbar.files-bar button.flat-tool:hover, window.stillo-files headerbar.files-bar menubutton.flat-tool > button:hover,\n"
"window.stillo-files headerbar.files-bar button.ops-button:hover { background-color: alpha(@fs_ink, 0.08); color: @fs_ink; }\n"
"window.stillo-files headerbar.files-bar button.flat-tool:disabled { color: alpha(@fs_ink, 0.28); }\n"
"window.stillo-files headerbar.files-bar button.flat-tool:checked { background-color: alpha(@fs_ink, 0.12); }\n"
"window.stillo-files .view-switch { border-radius: 8px; background-color: alpha(@fs_ink, 0.06); padding: 2px; }\n"
"window.stillo-files .view-switch button { min-width: 30px; min-height: 24px; padding: 0 4px; border: none;\n"
"  border-radius: 6px; background: none; box-shadow: none; color: alpha(@fs_ink, 0.72); }\n"
"window.stillo-files .view-switch button:checked { background-color: @fs_raised; color: @fs_ink;\n"
"  box-shadow: 0 1px 2px alpha(black, 0.16), 0 0 0 1px alpha(@fs_ink, 0.05); }\n"
"window.stillo-files .files-title { font-weight: 700; font-size: 1.08em; }\n"
/* path bar */
"window.stillo-files .path-bar button { min-height: 26px; padding: 0 6px; border: none; border-radius: 6px;\n"
"  background: none; box-shadow: none; color: @fs_muted; font-weight: 500; }\n"
"window.stillo-files .path-bar button:hover { background-color: alpha(@fs_ink, 0.08); color: @fs_ink; }\n"
"window.stillo-files .path-bar button.current { color: @fs_ink; font-weight: 700; }\n"
"window.stillo-files .path-bar .sep { color: alpha(@fs_ink, 0.35); }\n"
"window.stillo-files .path-bar.drop button.drop-target { background-color: alpha(@fs_accent, 0.18); }\n"
"window.stillo-files entry.location { min-height: 30px; border-radius: 8px; }\n"
"window.stillo-files entry.search { min-height: 30px; border-radius: 8px; }\n"
/* sidebar */
"window.stillo-files .files-sidebar { background-color: @fs_side; box-shadow: inset -1px 0 alpha(@fs_ink, 0.08); }\n"
"window.stillo-files .files-sidebar list { background: none; padding: 0 8px 8px 8px; }\n"
"window.stillo-files .files-sidebar row { min-height: 30px; padding: 0 8px; border-radius: 7px; margin: 0;\n"
"  color: @fs_ink; background: none; }\n"
"window.stillo-files .files-sidebar row:hover { background-color: alpha(@fs_ink, 0.05); }\n"
"window.stillo-files .files-sidebar row:selected, window.stillo-files .files-sidebar row:selected:focus {\n"
"  background-color: alpha(@fs_ink, 0.11); color: @fs_ink; }\n"
"window.stillo-files .files-sidebar row image.place-icon { color: @fs_accent; }\n"
"window.stillo-files .files-sidebar row.drop-target { background-color: alpha(@fs_accent, 0.22); }\n"
"window.stillo-files .files-sidebar row.heading { min-height: 26px; padding-top: 10px; background: none; }\n"
"window.stillo-files .files-sidebar row.heading label { font-size: 0.82em; font-weight: 700; color: @fs_muted; }\n"
"window.stillo-files .files-sidebar row button.eject { min-width: 22px; min-height: 22px; padding: 0; border: none;\n"
"  border-radius: 50%%; background: none; box-shadow: none; color: @fs_muted; }\n"
"window.stillo-files .files-sidebar row button.eject:hover { background-color: alpha(@fs_ink, 0.10); color: @fs_ink; }\n"
"window.stillo-files .files-sidebar levelbar { margin-top: 2px; }\n"
"window.stillo-files .files-sidebar levelbar block.filled { background-color: @fs_accent; border: none; }\n"
"window.stillo-files .files-sidebar levelbar block.empty { background-color: alpha(@fs_ink, 0.10); border: none; }\n"
"window.stillo-files .files-sidebar levelbar trough { min-height: 3px; padding: 0; border: none; background: none; }\n"
"window.stillo-files .files-sidebar levelbar block { min-height: 3px; border-radius: 2px; }\n"
/* tabs */
"window.stillo-files .tab-strip { background-color: @fs_bg; padding: 4px 8px; box-shadow: inset 0 -1px alpha(@fs_ink, 0.10); }\n"
"window.stillo-files .tab-strip .files-tab { min-height: 28px; padding: 0 6px 0 12px; border-radius: 7px; color: @fs_muted; }\n"
"window.stillo-files .tab-strip .files-tab:hover { background-color: alpha(@fs_ink, 0.05); color: @fs_ink; }\n"
"window.stillo-files .tab-strip .files-tab.current { background-color: @fs_raised; color: @fs_ink;\n"
"  box-shadow: 0 1px 2px alpha(black, 0.14), 0 0 0 1px alpha(@fs_ink, 0.06); }\n"
"window.stillo-files .tab-strip .files-tab label { font-weight: 500; }\n"
"window.stillo-files .tab-strip .files-tab button { min-width: 18px; min-height: 18px; padding: 0; border: none;\n"
"  border-radius: 50%%; background: none; box-shadow: none; opacity: 0.6; }\n"
"window.stillo-files .tab-strip .files-tab button:hover { opacity: 1; background-color: alpha(@fs_ink, 0.10); }\n"
"window.stillo-files .tab-strip button.add-tab { min-width: 26px; min-height: 26px; padding: 0; border: none;\n"
"  border-radius: 50%%; background: none; box-shadow: none; color: @fs_muted; }\n"
/* content */
"window.stillo-files .files-view, window.stillo-files .files-view.view { background-color: @fs_view; color: @fs_ink; }\n"
"window.stillo-files treeview.files-view { -GtkTreeView-horizontal-separator: 4; }\n"
"window.stillo-files treeview.files-view:selected, window.stillo-files treeview.files-view:selected:focus {\n"
"  background-color: @fs_accent; color: @fs_on_accent; }\n"
"window.stillo-files treeview.files-view.unfocused:selected { background-color: alpha(@fs_ink, 0.14); color: @fs_ink; }\n"
"window.stillo-files treeview.files-view header button { background: none; border: none; box-shadow: none;\n"
"  font-size: 0.86em; font-weight: 600; color: @fs_muted; padding: 4px 8px;\n"
"  border-bottom: 1px solid alpha(@fs_ink, 0.08); border-right: 1px solid alpha(@fs_ink, 0.05); }\n"
"window.stillo-files treeview.files-view.dnd-target, window.stillo-files iconview.files-view.dnd-target {}\n"
"window.stillo-files treeview.files-view:drop(active) { border: none; }\n"
"window.stillo-files iconview.files-view { padding: 8px; }\n"
"window.stillo-files iconview.files-view:selected { background-color: transparent; color: @fs_ink; }\n"
"window.stillo-files iconview.files-view .cell:selected, window.stillo-files iconview.files-view:selected:focus {\n"
"  background-color: alpha(@fs_ink, 0.10); border-radius: 8px; color: @fs_ink; }\n"
"window.stillo-files .column-view treeview.files-view { border-right: 1px solid alpha(@fs_ink, 0.08); }\n"
"window.stillo-files .column-preview { background-color: @fs_view; padding: 24px; }\n"
"window.stillo-files .column-preview .preview-name { font-weight: 700; font-size: 1.1em; }\n"
"window.stillo-files .column-preview .preview-key { color: @fs_muted; font-size: 0.9em; }\n"
"window.stillo-files .column-preview .preview-value { font-size: 0.9em; }\n"
"window.stillo-files .empty-state { color: @fs_muted; }\n"
"window.stillo-files .empty-state .title { font-size: 1.3em; font-weight: 700; color: alpha(@fs_ink, 0.6); }\n"
"window.stillo-files .banner { background-color: alpha(@fs_accent, 0.10); padding: 6px 12px;\n"
"  box-shadow: inset 0 -1px alpha(@fs_ink, 0.08); }\n"
"window.stillo-files .banner label { font-weight: 500; }\n"
"window.stillo-files .status-bar { min-height: 28px; padding: 0 12px; background-color: @fs_bg;\n"
"  box-shadow: inset 0 1px alpha(@fs_ink, 0.08); }\n"
"window.stillo-files .status-bar label { font-size: 0.86em; color: @fs_muted; font-feature-settings: \"tnum\"; }\n"
"window.stillo-files .status-bar scale { min-width: 96px; margin: 0; padding: 0; }\n"
"window.stillo-files .status-bar scale trough { min-height: 3px; }\n"
"window.stillo-files .status-bar scale slider { min-width: 12px; min-height: 12px; margin: -5px; }\n"
"window.stillo-files .status-bar scale highlight { background-color: @fs_accent; }\n"
"window.stillo-files .search-bar { background-color: @fs_bg; padding: 6px 12px; box-shadow: inset 0 -1px alpha(@fs_ink, 0.08); }\n"
"window.stillo-files .search-bar button.scope { min-height: 24px; padding: 0 10px; border-radius: 12px; border: none;\n"
"  box-shadow: none; background: alpha(@fs_ink, 0.06); color: @fs_ink; font-weight: 500; }\n"
"window.stillo-files .search-bar button.scope:checked { background: @fs_accent; color: @fs_on_accent; }\n"
"popover.files-popover, popover.files-popover.background { padding: 10px; }\n"
"popover .op-title { font-weight: 600; }\n"
"popover .op-row progressbar trough { min-height: 5px; border-radius: 3px; }\n"
"popover .op-row progressbar progress { min-height: 5px; border-radius: 3px; background-color: @fs_accent; }\n"
/* quick look */
"#quick-look-backdrop { background-color: alpha(black, 0.30); }\n"
"box.quick-look { background-color: @fs_bg; border-radius: 12px; box-shadow: 0 12px 40px alpha(black, 0.35), 0 0 0 1px alpha(@fs_ink, 0.10); }\n"
"box.quick-look .ql-bar { padding: 8px 10px; background-color: alpha(@fs_ink, 0.04);\n"
"  box-shadow: inset 0 -1px alpha(@fs_ink, 0.08); border-radius: 12px 12px 0 0; }\n"
"box.quick-look .ql-title { font-weight: 700; }\n"
"box.quick-look .ql-meta { color: @fs_muted; font-size: 0.9em; }\n"
"box.quick-look textview, box.quick-look textview text { background-color: @fs_view; font-family: monospace;\n"
"  font-size: 0.92em; }\n"
"box.quick-look .ql-body { background-color: @fs_view; border-radius: 0 0 12px 12px; }\n"
"box.quick-look button { border-radius: 7px; }\n"
"box.quick-look button.suggested-action { background-image: none; background-color: @fs_accent; color: @fs_on_accent;\n"
"  border: none; box-shadow: none; }\n"
"window.stillo-files button.suggested-action, dialog button.suggested-action { background-image: none;\n"
"  background-color: @fs_accent; color: @fs_on_accent; border-color: transparent; }\n"
/* dialogs (properties, compress, connect, rename, conflicts) */
"dialog, messagedialog { background-color: @fs_bg; color: @fs_ink; }\n"
"dialog headerbar, messagedialog headerbar { background-color: @fs_bg; background-image: none; border: none;\n"
"  box-shadow: inset 0 -1px alpha(@fs_ink, 0.08); }\n"
"dialog headerbar .title { font-weight: 700; }\n"
"dialog notebook, dialog notebook > stack { background-color: @fs_bg; border: none; }\n"
"dialog notebook > header { background-color: @fs_bg; border: none; box-shadow: inset 0 -1px alpha(@fs_ink, 0.08); }\n"
"dialog notebook > header tab { border: none; background: none; box-shadow: none; color: @fs_muted; font-weight: 500; }\n"
"dialog notebook > header tab:checked { color: @fs_ink; box-shadow: inset 0 -2px @fs_accent; }\n"
"dialog button, messagedialog button { border-radius: 7px; }\n"
"dialog entry, dialog combobox button, dialog spinbutton { border-radius: 7px; }\n"
"dialog entry:focus { border-color: @fs_accent; box-shadow: inset 0 0 0 1px @fs_accent; }\n"
"dialog checkbutton check:checked, dialog radiobutton radio:checked { background-color: @fs_accent; border-color: @fs_accent;\n"
"  color: @fs_on_accent; background-image: none; }\n"
".files-props .prop-key { color: @fs_muted; }\n"
".files-props .prop-title { font-weight: 700; font-size: 1.15em; }\n"
".files-rename .preview-new { color: @fs_accent; }\n";

static GtkCssProvider *provider;
static GSettings *interface_prefs;

gboolean style_dark(void) {
    if (!interface_prefs) return FALSE;
    g_autofree char *scheme = g_settings_get_string(interface_prefs, "color-scheme");
    if (g_str_equal(scheme, "prefer-dark")) return TRUE;
    if (g_str_equal(scheme, "prefer-light")) return FALSE;
    g_autofree char *theme = g_settings_get_string(interface_prefs, "gtk-theme");
    return theme && g_str_has_suffix(theme, "-dark");
}

void style_accent(GdkRGBA *color) {
    gdk_rgba_parse(color, fg_palette_color(fg_palette_current(interface_prefs), style_dark(), FG_TONE_ACCENT));
}

static void load(void) {
    gboolean dark = style_dark();
    const FgPalette *p = fg_palette_current(interface_prefs);
    g_object_set(gtk_settings_get_default(), "gtk-application-prefer-dark-theme", dark, NULL);
    g_autofree char *text = g_strdup_printf(css,
        fg_palette_or(p, dark, FG_TONE_SURFACE, dark ? "#2a2a2c" : "#f6f6f8"), fg_palette_or(p, dark, FG_TONE_BACKGROUND, dark ? "#252527" : "#ececef"), fg_palette_or(p, dark, FG_TONE_VIEW, dark ? "#1e1e20" : "#ffffff"),
        fg_palette_or(p, dark, FG_TONE_INK, dark ? "#f2f2f7" : "#1d1d1f"), fg_palette_or(p, dark, FG_TONE_MUTED, dark ? "#98989f" : "#6e6e73"), fg_palette_or(p, dark, FG_TONE_ACCENT, dark ? "#0a84ff" : "#007aff"),
        p != &fg_palettes[0] && dark ? "mix(@fs_bg, @fs_ink, 0.07)" : dark ? "#3a3a3c" : "#ffffff", dark ? "#232325" : "#f5f5f7", dark ? "#ffd60a" : "#f5a623",
        fg_palette_color(p, dark, FG_TONE_ON_ACCENT));
    g_autoptr(GError) error = NULL;
    if (!gtk_css_provider_load_from_data(provider, text, -1, &error))
        g_warning("Stillo Files style: %s", error->message);
}

static void scheme_changed(GSettings *s, const char *key, gpointer unused) {
    (void)s;
    (void)key;
    (void)unused;
    load();
}

void style_install(void) {
    GSettingsSchemaSource *src = g_settings_schema_source_get_default();
    g_autoptr(GSettingsSchema) schema = src ? g_settings_schema_source_lookup(src, "org.gnome.desktop.interface", TRUE)
                                            : NULL;
    if (schema && g_settings_schema_has_key(schema, "color-scheme")) {
        interface_prefs = g_settings_new("org.gnome.desktop.interface");
        g_signal_connect(interface_prefs, "changed::color-scheme", G_CALLBACK(scheme_changed), NULL);
        g_signal_connect(interface_prefs, "changed::gtk-theme", G_CALLBACK(scheme_changed), NULL);
    }
    provider = gtk_css_provider_new();
    load();
    gtk_style_context_add_provider_for_screen(gdk_screen_get_default(), GTK_STYLE_PROVIDER(provider),
                                              GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
}
