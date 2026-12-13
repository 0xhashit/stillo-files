<img src="docs/readme/icon.svg" width="96" height="96" alt="">

# Stillo Files

A Finder-like file manager for the Stillo desktop: a sidebar of places, tabs, grid, list and column views, Quick Look previews, compress and extract, batch rename, search, and network places (SFTP, SMB, NFS). It needs only GTK 3, GLib and libarchive, so it runs on any desktop.

![Stillo Files](docs/readme/st-files.webp)

![Quick Look](docs/readme/cut-files-ql.webp)

## Build and install

    meson setup build && meson compile -C build
    makepkg -fi        # Arch and Manjaro: builds and installs the stillo-files package

Optional: `poppler-glib` (PDF previews), `gvfs-smb`, `gvfs-mtp`, `gvfs-nfs`, `ffmpegthumbnailer`. Make it the folder default with `stillo-files --set-default` or in Stillo's Settings > Default Apps.

Part of [Stillo](https://github.com/0xhashit/stillo-desktop). The sources sit at `src/files`, the same path as in the desktop tree.
