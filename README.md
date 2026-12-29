<img src="docs/readme/icon.svg" width="96" height="96" alt="">

# Stillo Files

Browse local folders and network shares in tabs. Files offers grid, list and column views, Quick Look previews, drag and drop, archives, batch rename and search. It runs independently of the Stillo desktop.

![Stillo Files](docs/readme/st-files.webp)

![Quick Look](docs/readme/cut-files-ql.webp)

## Install

Download the [latest release](https://github.com/stillo-org/stillo-files/releases/latest) for Linux x86-64. Choose the AppImage for bundled libraries or the smaller executable to use installed libraries. Both [portable builds](packaging/portable/README.md) embed the settings schema and icons.

Use **Ctrl+1**, **Ctrl+2** or **Ctrl+3** to switch views, and **Ctrl+H** to show hidden files. Outside Stillo, Files saves these choices in `$XDG_CONFIG_HOME/stillo/files/preferences.ini` (usually under `~/.config`). On Stillo, it uses the desktop settings profile.

Add Stillo's signed package repository once ([steps on stillo.org](https://stillo.org/packages.html)), then install the package. On Arch Linux or Manjaro:

    sudo pacman -S stillo-files

On Ubuntu 24.04, Ubuntu 26.04 or Debian 13 (64-bit PCs):

    sudo apt install stillo-files

[Stillo Linux](https://github.com/stillo-org/stillo-linux) includes Files. Once the desktop entry is installed, make Files the default folder app in Stillo's Settings → Default Apps or with `stillo-files --set-default`.

## Build from source

Install Meson, Ninja, pkg-config and development packages for GTK 3, GLib and libarchive. Include Poppler GLib for PDF previews.

    meson setup build && meson compile -C build && meson test -C build
    makepkg -fi        # or build and install the pacman package

GVfs backends provide network shares, phones and cameras. Install `ffmpegthumbnailer` for video thumbnails.

## License

Apache-2.0, see [LICENSE](LICENSE) and [NOTICE](NOTICE). The built program links poppler-glib, so binaries built with PDF previews are distributed under GPL-3.0 terms.

Part of [Stillo](https://github.com/stillo-org/stillo-desktop). The sources sit at `src/files`, the same path as in the full Stillo tree, so `stillo-linux/tools/assemble-tree` can lay every repository back into one tree.
