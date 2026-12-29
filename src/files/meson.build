# Stillo Files, the file manager. It ships as its own package (stillo-files); see packaging/arch/PKGBUILD.
files_deps = [dependency('gtk+-3.0'), dependency('gio-unix-2.0'), dependency('libarchive'),
              meson.get_compiler('c').find_library('m', required: false)]
files_args = ['-DSTILLO_FILES_VERSION="' + meson.project_version() + '"', '-Wno-missing-field-initializers', '-D_GNU_SOURCE',
              '-DFILES_DATADIR="' + (get_option('prefix') / get_option('datadir') / 'stillo-files') + '"']
# The first page of PDFs in Quick Look, when poppler-glib is there.
poppler_dep = dependency('poppler-glib', required: false)
if poppler_dep.found()
  files_deps += poppler_dep
  files_args += '-DHAVE_POPPLER'
endif
schema = custom_target('files-schema', input: 'org.stillo.files.gschema.xml', output: 'gschemas.compiled',
  command: [find_program('glib-compile-schemas'), '--strict', '--targetdir', '@OUTDIR@', meson.current_source_dir()])
resources = import('gnome').compile_resources('files-assets', 'files.gresource.xml',
  source_dir: [meson.current_build_dir(), meson.current_source_dir()], dependencies: schema)
executable('stillo-files', resources, '../settings/app-preferences.c', '../settings/rows.c',
  ['main.c', 'window.c', 'view.c', 'dir.c', 'sidebar.c', 'ops.c', 'archive.c', 'thumbs.c', 'places.c',
   'preview.c', 'props.c', 'rename.c', 'search.c', 'connect.c', 'openwith.c', 'style.c'],
  dependencies: files_deps, c_args: files_args, install: true)
install_data('org.stillo.Files.desktop', install_dir: get_option('datadir') / 'applications')
install_data('org.stillo.Files.svg', install_dir: get_option('datadir') / 'icons/hicolor/scalable/apps')
install_data('org.stillo.files.gschema.xml', install_dir: get_option('datadir') / 'glib-2.0' / 'schemas')
install_subdir('icons', install_dir: get_option('datadir') / 'stillo-files')
prefs_test = executable('test-files-preferences', resources, '../settings/preferences-test.c',
  '../settings/app-preferences.c', '../settings/rows.c',
  dependencies: [dependency('gtk+-3.0')], build_by_default: false)
test('files: standalone and Stillo settings stay separate', prefs_test,
     args: ['org.stillo.files', 'terminal', 'files'])
