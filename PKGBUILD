pkgname=hyprsnow-interactive
conflicts=('hyprsnow' 'hyprsnow-interactive-git')
pkgver=0.2.1
pkgrel=1
pkgdesc="Wayland snowfall with interactive Hyprland and Niri backends"
arch=('x86_64' 'aarch64')
url="https://github.com/tocendence-source/hyprsnow"
license=('LicenseRef-All-Rights-Reserved')
depends=('wayland' 'libglvnd' 'gcc-libs' 'glibc' 'libxkbcommon')
makedepends=('wayland-protocols' 'pkgconf' 'cargo')
source=(Makefile main.cpp tests.cpp hyprsnow.conf hyprsnow.desktop wlr-layer-shell-unstable-v1.xml)

# makepkg flattens local source paths. Preserve the Cargo layout and check each input.
prepare() {
    mkdir -p nirisnow/src
    cp "$startdir"/nirisnow/Cargo.{toml,lock} nirisnow/
    cp "$startdir"/nirisnow/src/{config,main,niri,physics,renderer}.rs nirisnow/src/
    sha256sum -c <<'SUMS'
9ac7641811e293a0aac2bd39f53ab7500f8a23048aeafe5f811311958945ae1c  nirisnow/Cargo.lock
f2a9697eb674198eaeb7d4e60f0c901b6002750cd4d9224597e8200098bd4883  nirisnow/Cargo.toml
b42884f85d6fea7c6cc32a039465138ba46d59e40aca318e0be3e01caa4ea59b  nirisnow/src/config.rs
596bcd4d010d6155c144ac7a5acace0c522b6574fb422e3afee475aeb0fad842  nirisnow/src/main.rs
98e4906858a53860db7d25d6eb0352c525d575024c77fe0fff2154679bd2995b  nirisnow/src/niri.rs
be8a7530213e9d3fbdb6e66e14c2b57d43b1d3a11c04937d342685a9c2bc82f6  nirisnow/src/physics.rs
bf24ae8bc5d01ac94a169ace697a09563174f8853e0d34100e4f6c432ac2dd2a  nirisnow/src/renderer.rs
SUMS
}

build() {
    make WITH_NIRI=1
}

check() {
    make WITH_NIRI=1 check
}

package() {
    make WITH_NIRI=1 DESTDIR="$pkgdir" PREFIX=/usr install
    install -Dm644 wlr-layer-shell-unstable-v1.xml "$pkgdir/usr/share/licenses/$pkgname/wlr-layer-shell-unstable-v1.xml"
}
sha256sums=('32c779305c35419b9f30643b9b0ef2f548f914315e156ca36f5c8f86b8b673aa'
            '6ee7e5e39fae20198bdca4afaedeb6a5e78c3a7e8d1702f2ca11c51ed942b0da'
            '647f5a3d9b89bce915537a0848ccc07a20dc4f2ed612c3a26b1916911af63255'
            '67bffff7ac90aac953e38f0a8d43ea5e88c69ee3c17daf726a76c3f64c0fce6b'
            'a069e76f128e421588cdd3acef9211f0ebbd74c86b9db452b96c42130f9bbdc7'
            '996b8c66e1c2276c443336d4cb174634e8e5948823779042f244930525b79cc2')
