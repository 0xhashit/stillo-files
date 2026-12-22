<img src="docs/readme/icon.svg" width="96" height="96" alt="">

# Stillo Files

A Finder-like file manager: a sidebar of places, tabs, grid, list and column views, Quick Look previews (including PDFs), drag and drop, compress and extract, batch rename, search, file properties and network places (SFTP, SMB, NFS, phones and cameras through GVfs). It needs only GTK 3, GLib and libarchive, so it runs on any desktop.

![Stillo Files](docs/readme/st-files.webp)

![Quick Look](docs/readme/cut-files-ql.webp)

## Install

Add Stillo's signed package repository once ([steps on stillo.org](https://stillo.org/packages.html)), then install the package. On Arch Linux or Manjaro:

    sudo pacman -S stillo-files

On Ubuntu 24.04, Ubuntu 26.04 or Debian 13 (64-bit PCs):

    sudo apt install stillo-files

[Stillo Linux](https://github.com/0xhashit/stillo-linux) comes with it. Make it the folder default in Stillo's Settings > Default Apps, or with `stillo-files --set-default`.

## Build from source

    meson setup build && meson compile -C build
    makepkg -fi        # or build and install the pacman package

Optional at run time: `poppler-glib` (PDF previews), `gvfs-smb`, `gvfs-mtp`, `gvfs-nfs`, `ffmpegthumbnailer`.

## License

Apache-2.0, see [LICENSE](LICENSE) and [NOTICE](NOTICE). The built program links poppler-glib, so binaries built with PDF previews are distributed under GPL-3.0 terms.

Part of [Stillo](https://github.com/0xhashit/stillo-desktop). The sources sit at `src/files`, the same path as in the full Stillo tree, so `stillo-linux/tools/assemble-tree` can lay every repository back into one tree.
