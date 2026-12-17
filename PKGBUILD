
# Maintainer: Igi
pkgname=arqwm
pkgver=0.2.1
pkgrel=1
pkgdesc="Wayland compositor based on wlroots 0.20"
arch=('x86_64' 'aarch64')
url="https://github.com/Igi11111/ArqOS"
license=('CC0-1.0')

depends=(
    'wlroots0.20'
    'wayland'
    'libxkbcommon'
    'cairo'
)

makedepends=(
    'gcc'
    'make'
    'pkgconf'
    'libdrm'
)

source=(
    'arqwm.c'
    'Makefile'
    'arqwm.desktop'
)

sha256sums=('SKIP' 'SKIP' 'SKIP')

build() {
    cd "$srcdir"
    make
}

package() {
    cd "$srcdir"

    install -Dm755 arqwm \
        "$pkgdir/usr/bin/arqwm"

    install -Dm644 arqwm.desktop \
        "$pkgdir/usr/share/wayland-sessions/arqwm.desktop"
}
