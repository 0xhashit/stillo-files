# Linux binaries

**Build Linux binaries** runs independently of package publishing on pushes to main, pull requests and manual runs. Get the release files or unpack the artifact from GitHub Actions. Run `sha256sum -c stillo-*.sha256` in the folder containing both executables and their checksum list. Use `chmod +x` on the file you want to run.

* The **AppImage** includes GTK 3 and the app libraries for x86-64 Linux desktops with glibc 2.39 or later. Use `--appimage-extract-and-run` on systems without FUSE.
* The smaller **native executable** loads your distribution’s shared libraries. Both formats include the app’s settings schema and icons. Neither needs the Stillo desktop.

## Desktop integration

Terminal, Notes and Mail open their preferences with **Ctrl+,**. On Stillo this opens the corresponding page in Stillo Settings. On other desktops the app opens its own settings window, even if Stillo is installed. Files and System Monitor keep their controls inside their main windows.

Standalone preferences are in `$XDG_CONFIG_HOME/stillo/<app>/preferences.ini`, usually under `~/.config`. Stillo ignores these files. Your documents, notes, mail accounts and local mail remain available when you switch desktops.

* **Files** uses your desktop’s GVfs services for network mounts and trash. Registering a default file manager requires an installed desktop entry.
* **Mail** stores passwords in your desktop’s Secret Service keyring. Signing and encryption use GnuPG. The AppImage includes WebKitGTK and its helper processes. Mail’s AppImage needs an executable `/tmp` for the WebKit helper processes and a system that supports WebKit’s sandbox.
* **Notes** uses Secret Service for optional Notion sync. Voice and AI features need Stillo Agent.
* **System Monitor** can use the host’s NVIDIA driver for GPU measurements.
* **Terminal** opens your system shell. Clipboard history can use an installed clipboard manager.

## Build and test

Use Ubuntu 24.04 amd64 and the dependencies listed in this repository’s binary workflow. Replace `mail` below with the application name in your checkout (`files`, `mail`, `monitor`, `notes` or `terminal`).

    packaging/portable/build mail
    packaging/portable/check mail

Set `APPIMAGE_RUNTIME` to the pinned runtime file for an offline build. The builder verifies the runtime’s SHA-256 digest. The checks run in a private home directory with a fresh D-Bus session and virtual X server.

## Publishing a release

Set the version in `meson.build` and add notes in `releases/v<VERSION>.md` for that version. In GitHub Actions, run **Build Linux binaries** on `main` and select **Publish a GitHub release**. Only a manual run with this option can publish. The release job checks the version, the release notes and both checksums before creating a new tag at the tested commit. Existing tags are left alone.
