# Builds stillo-files from this checkout:  makepkg -f
# Each build gets a date-based version, so pacman -U always treats it as an upgrade.
pkgname=stillo-files
pkgver=0.1.0
pkgrel=1
pkgdesc='Stillo Files: a Finder-like file manager with a sidebar, tabs, grid, list and column views, Quick Look and network places'
arch=('x86_64')
url='https://stillo.org'
license=('Apache-2.0')
depends=(gtk3 glib2 libarchive poppler-glib gvfs)
makedepends=(meson ninja pkgconf gtk3 libarchive poppler-glib)
optdepends=(
  'gvfs-smb: Windows shares (smb://) in Connect to Server and Network'
  'gvfs-mtp: phones and cameras over USB'
  'gvfs-gphoto2: cameras over PTP'
  'gvfs-nfs: NFS shares'
  'ffmpegthumbnailer: thumbnails of videos'
  'stillo-terminal: Open in Terminal'
  'inter-font: the Stillo interface font'
)
options=(!debug)

_tree="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" 2>/dev/null && pwd)"
[[ -f "$_tree/meson.build" ]] || _tree="${startdir:-.}"

pkgver() {
  local base
  base=$(sed -n "s/^project('stillo-files', *'c', *version: *'\([^']*\)'.*/\1/p" "$_tree/meson.build")
  printf '%s.r%s' "${base:-0}" "$(date -u +%Y%m%d.%H%M%S)"
}

build() {
  meson setup "$srcdir/build" "$_tree" \
    --prefix /usr --libexecdir lib --sbindir bin \
    --buildtype plain --auto-features enabled --wrap-mode nodownload -D b_pie=true
  meson compile -C "$srcdir/build"
}

package() {
  meson install -C "$srcdir/build" --destdir "$pkgdir" --no-rebuild
  install -Dm644 "$_tree/NOTICE" "$pkgdir/usr/share/licenses/$pkgname/NOTICE"
}
