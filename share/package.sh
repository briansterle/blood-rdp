#!/bin/sh
set -eu

# Build separate blood-rdp, blood-rdp-server, and blood-rdp-manager packages
# from a checkout, with BLOOD_CPU=generic and a bundled wgpu-native library.

format="${1:-}"
case "$format" in
    rpm|deb) ;;
    *) echo "usage: $0 rpm|deb" >&2; exit 2 ;;
esac

root="$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"
out="${OUT:-$root/out}"
blood="${BLOOD:-blood}"
cpu="${BLOOD_CPU:-generic}"
version="${VERSION:-$(git -C "$root" describe --tags --match 'v*' --abbrev=0 2>/dev/null | sed 's/^v//' || true)}"
version="${version:-0.1.0}"
release="${RELEASE:-1}"
wgpu_lib="${WGPU_NATIVE_LIB:-/usr/local/lib/libwgpu_native.so}"

need() {
    command -v "$1" >/dev/null 2>&1 || { echo "missing required tool: $1" >&2; exit 1; }
}

need patchelf
need readelf
need ldd

if [ ! -f "$wgpu_lib" ]; then
    echo "missing wgpu-native library: $wgpu_lib (set WGPU_NATIVE_LIB)" >&2
    exit 1
fi

work="$(mktemp -d "${TMPDIR:-/tmp}/blood-rdp-pkg.XXXXXX")"
trap 'rm -rf "$work"' EXIT

BLOOD_CPU="$cpu" make -C "$root" BLOOD="$blood" all
mkdir -p "$out"

desktop_refresh='if command -v update-mime-database >/dev/null 2>&1; then
    update-mime-database /usr/share/mime >/dev/null 2>&1 || :
fi
if command -v update-desktop-database >/dev/null 2>&1; then
    update-desktop-database -q /usr/share/applications >/dev/null 2>&1 || :
fi
if command -v gtk-update-icon-cache >/dev/null 2>&1; then
    gtk-update-icon-cache -q /usr/share/icons/hicolor >/dev/null 2>&1 || :
fi'

build_rpm() {
    need rpmbuild
    need rpm

    libdir="$(rpm --eval '%_libdir')"
    privlibdir="$libdir/blood-rdp-manager"
    stage="$work/stage"
    topdir="$work/rpmbuild"
    mkdir -p "$stage/bin" "$topdir/BUILD" "$topdir/RPMS" "$topdir/SOURCES" "$topdir/SPECS" "$topdir/SRPMS"

    cp "$root/out/blood-rdp" "$root/out/blood-rdp-server" "$root/out/blood-rdp-manager" "$stage/bin/"
    cp "$wgpu_lib" "$stage/libwgpu_native.so"
    chmod 755 "$stage/bin/"* "$stage/libwgpu_native.so"
    patchelf --set-rpath "$privlibdir" "$stage/bin/blood-rdp-manager"

    cat > "$topdir/SPECS/blood-rdp.spec" <<EOF
%global debug_package %{nil}
%global _build_id_links none
%global source_date_epoch_from_changelog 0
%global privlibdir $privlibdir
%global __provides_exclude_from ^%{privlibdir}/.*\$
%global __requires_exclude ^libwgpu_native\\.so.*\$

Name:           blood-rdp
Version:        $version
Release:        $release%{?dist}
Summary:        Remote Desktop Protocol (RDP) client
License:        Apache-2.0
Recommends:     fuse3, openh264, cups-libs

%description
A Remote Desktop Protocol (RDP) client written in Blood. Connects to Windows,
FreeRDP, xrdp, and blood-rdp-server sessions.

%package -n blood-rdp-server
Summary:        Remote Desktop Protocol (RDP) server
Recommends:     xorg-x11-server-Xvfb, setxkbmap, fuse3, pipewire, openh264

%description -n blood-rdp-server
A Remote Desktop Protocol (RDP) server written in Blood that shares a
desktop on X11 or Wayland, or one of its own in Xvfb, with up to 32 clients.

%package -n blood-rdp-manager
Summary:        Window to manage saved blood-rdp connections
Requires:       blood-rdp = %{version}-%{release}
Recommends:     vulkan-loader, mesa-vulkan-drivers

%description -n blood-rdp-manager
A graphical window listing saved remote computers and starting blood-rdp for
each connection. Includes wgpu-native in a private library directory.

%install
install -d %{buildroot}%{_bindir} %{buildroot}%{_mandir}/man1
install -m 755 "$stage/bin/blood-rdp" %{buildroot}%{_bindir}/blood-rdp
install -m 755 "$stage/bin/blood-rdp-server" %{buildroot}%{_bindir}/blood-rdp-server
install -m 755 "$stage/bin/blood-rdp-manager" %{buildroot}%{_bindir}/blood-rdp-manager
install -m 644 "$root/share/man/blood-rdp.1" %{buildroot}%{_mandir}/man1/blood-rdp.1
install -m 644 "$root/share/man/blood-rdp-server.1" %{buildroot}%{_mandir}/man1/blood-rdp-server.1
install -m 644 "$root/share/man/blood-rdp-manager.1" %{buildroot}%{_mandir}/man1/blood-rdp-manager.1
install -d %{buildroot}%{_prefix}/lib/systemd/user
sed 's|@BINDIR@|%{_bindir}|' "$root/share/blood-rdp-server.service" > %{buildroot}%{_prefix}/lib/systemd/user/blood-rdp-server.service
chmod 644 %{buildroot}%{_prefix}/lib/systemd/user/blood-rdp-server.service
install -d %{buildroot}%{_datadir}/applications %{buildroot}%{_datadir}/icons/hicolor/scalable/apps %{buildroot}%{_datadir}/mime/packages
install -m 644 "$root/share/blood-rdp.desktop" %{buildroot}%{_datadir}/applications/blood-rdp.desktop
install -m 644 "$root/share/blood-rdp.svg" %{buildroot}%{_datadir}/icons/hicolor/scalable/apps/blood-rdp.svg
install -m 644 "$root/share/blood-rdp.xml" %{buildroot}%{_datadir}/mime/packages/blood-rdp.xml
install -d %{buildroot}%{privlibdir}
install -m 755 "$stage/libwgpu_native.so" %{buildroot}%{privlibdir}/libwgpu_native.so
for pkg in blood-rdp blood-rdp-server blood-rdp-manager; do
    install -d "%{buildroot}%{_datadir}/licenses/\$pkg"
    install -m 644 "$root/LICENSE" "%{buildroot}%{_datadir}/licenses/\$pkg/LICENSE"
done

%post -n blood-rdp-manager
$desktop_refresh

%postun -n blood-rdp-manager
$desktop_refresh

%files
%license %{_datadir}/licenses/blood-rdp/LICENSE
%{_bindir}/blood-rdp
%{_mandir}/man1/blood-rdp.1*

%files -n blood-rdp-server
%license %{_datadir}/licenses/blood-rdp-server/LICENSE
%{_bindir}/blood-rdp-server
%{_mandir}/man1/blood-rdp-server.1*
%{_prefix}/lib/systemd/user/blood-rdp-server.service

%files -n blood-rdp-manager
%license %{_datadir}/licenses/blood-rdp-manager/LICENSE
%{_bindir}/blood-rdp-manager
%{_mandir}/man1/blood-rdp-manager.1*
%{_datadir}/applications/blood-rdp.desktop
%{_datadir}/icons/hicolor/scalable/apps/blood-rdp.svg
%{_datadir}/mime/packages/blood-rdp.xml
%{privlibdir}/libwgpu_native.so
EOF

    rpmbuild --define "_topdir $topdir" -bb "$topdir/SPECS/blood-rdp.spec"
    find "$topdir/RPMS" -type f -name '*.rpm' -exec cp -f {} "$out/" \;
    find "$out" -maxdepth 1 -type f -name 'blood-rdp*.rpm' | sort
}

deb_deps() {
    needed="$(for bin in "$@"; do
        readelf -d "$bin" | awk -F'[][]' '/\(NEEDED\)/{print $2}'
    done | grep -vx 'libwgpu_native\.so' | sort -u)"

    dep_list="$work/deps.$$"
    : > "$dep_list"
    for bin in "$@"; do
        ldd_out="$work/ldd.$$"
        ldd "$bin" > "$ldd_out"
        while read -r soname path; do
            printf '%s\n' "$needed" | grep -qx "$soname" || continue
            real="$(readlink -f "$path" 2>/dev/null || echo "$path")"
            pkg=""
            for cand in "$path" "/usr$path" "$real"; do
                pkg="$(dpkg -S "$cand" 2>/dev/null | grep -v "^diversion" | head -n 1 | cut -d: -f1 || true)"
                [ -n "$pkg" ] && break
            done
            if [ -z "$pkg" ]; then
                echo "could not find Debian package providing $soname ($path)" >&2
                return 1
            fi
            printf '%s\n' "$pkg" >> "$dep_list"
        done <<EOF
$(awk '/=> \//{print $1, $3} /^\t\/.*ld-linux/{s=$1; sub(".*/", "", s); print s, $1}' "$ldd_out")
EOF
        rm -f "$ldd_out"
    done
    sort -u "$dep_list" | paste -sd, - | sed 's/,/, /g'
    rm -f "$dep_list"
}

build_deb() {
    need dpkg-deb
    need dpkg

    arch="$(dpkg --print-architecture)"
    multiarch="$(dpkg-architecture -qDEB_HOST_MULTIARCH 2>/dev/null || echo x86_64-linux-gnu)"
    privlibdir="/usr/lib/$multiarch/blood-rdp-manager"

    # Stage manager copy with private RUNPATH before inspecting dependencies.
    staged_mgr="$work/blood-rdp-manager"
    cp "$root/out/blood-rdp-manager" "$staged_mgr"
    chmod 755 "$staged_mgr"
    patchelf --set-rpath "$privlibdir" "$staged_mgr"

    deps_client="$(deb_deps "$root/out/blood-rdp")"
    deps_server="$(deb_deps "$root/out/blood-rdp-server")"
    deps_manager="$(deb_deps "$staged_mgr" "$wgpu_lib")"

    make_pkg() {
        pkg="$1"
        desc_short="$2"
        desc_long="$3"
        depends="$4"
        recommends="$5"
        dir="$work/deb-$pkg"
        mkdir -p "$dir/DEBIAN" "$dir/usr/share/doc/$pkg"
        cp "$root/LICENSE" "$dir/usr/share/doc/$pkg/copyright"
        chmod 644 "$dir/usr/share/doc/$pkg/copyright"
        {
            echo "Package: $pkg"
            echo "Version: $version-$release"
            echo "Section: net"
            echo "Priority: optional"
            echo "Architecture: $arch"
            [ -n "$depends" ] && echo "Depends: $depends"
            [ -n "$recommends" ] && echo "Recommends: $recommends"
            echo "Maintainer: blood-rdp <blood-rdp@localhost>"
            echo "Description: $desc_short"
            echo " $desc_long"
        } > "$dir/DEBIAN/control"
        chmod 644 "$dir/DEBIAN/control"
    }

    make_pkg "blood-rdp" \
        "Remote Desktop Protocol (RDP) client" \
        "Connects to Windows, FreeRDP, xrdp, and blood-rdp-server sessions." \
        "$deps_client" \
        "fuse3, libcups2t64 | libcups2, libopenh264-8 | libopenh264-7"
    d="$work/deb-blood-rdp"
    install -d "$d/usr/bin" "$d/usr/share/man/man1"
    install -m 755 "$root/out/blood-rdp" "$d/usr/bin/blood-rdp"
    install -m 644 "$root/share/man/blood-rdp.1" "$d/usr/share/man/man1/blood-rdp.1"
    gzip -9n "$d/usr/share/man/man1/blood-rdp.1"
    dpkg-deb --root-owner-group --build "$d" "$out/blood-rdp_${version}-${release}_${arch}.deb"

    make_pkg "blood-rdp-server" \
        "Remote Desktop Protocol (RDP) server" \
        "Shares a desktop on X11 or Wayland, or one of its own, with up to 32 clients." \
        "$deps_server" \
        "xvfb, x11-xkb-utils, fuse3, pipewire, libopenh264-8 | libopenh264-7"
    d="$work/deb-blood-rdp-server"
    install -d "$d/usr/bin" "$d/usr/share/man/man1" "$d/usr/lib/systemd/user"
    install -m 755 "$root/out/blood-rdp-server" "$d/usr/bin/blood-rdp-server"
    install -m 644 "$root/share/man/blood-rdp-server.1" "$d/usr/share/man/man1/blood-rdp-server.1"
    gzip -9n "$d/usr/share/man/man1/blood-rdp-server.1"
    sed 's|@BINDIR@|/usr/bin|' "$root/share/blood-rdp-server.service" > "$d/usr/lib/systemd/user/blood-rdp-server.service"
    chmod 644 "$d/usr/lib/systemd/user/blood-rdp-server.service"
    dpkg-deb --root-owner-group --build "$d" "$out/blood-rdp-server_${version}-${release}_${arch}.deb"

    make_pkg "blood-rdp-manager" \
        "Window to manage saved blood-rdp connections" \
        "Lists saved remote computers and starts blood-rdp for each connection." \
        "blood-rdp (= $version-$release), $deps_manager" \
        "libvulkan1, mesa-vulkan-drivers"
    d="$work/deb-blood-rdp-manager"
    install -d "$d/usr/bin" "$d/usr/share/man/man1" "$d$privlibdir" \
        "$d/usr/share/applications" "$d/usr/share/icons/hicolor/scalable/apps" "$d/usr/share/mime/packages"
    install -m 755 "$staged_mgr" "$d/usr/bin/blood-rdp-manager"
    install -m 644 "$root/share/man/blood-rdp-manager.1" "$d/usr/share/man/man1/blood-rdp-manager.1"
    gzip -9n "$d/usr/share/man/man1/blood-rdp-manager.1"
    install -m 755 "$wgpu_lib" "$d$privlibdir/libwgpu_native.so"
    install -m 644 "$root/share/blood-rdp.desktop" "$d/usr/share/applications/blood-rdp.desktop"
    install -m 644 "$root/share/blood-rdp.svg" "$d/usr/share/icons/hicolor/scalable/apps/blood-rdp.svg"
    install -m 644 "$root/share/blood-rdp.xml" "$d/usr/share/mime/packages/blood-rdp.xml"
    for hook in postinst postrm; do
        printf '#!/bin/sh\nset -e\n%s\n' "$desktop_refresh" > "$d/DEBIAN/$hook"
        chmod 755 "$d/DEBIAN/$hook"
    done
    dpkg-deb --root-owner-group --build "$d" "$out/blood-rdp-manager_${version}-${release}_${arch}.deb"

    find "$out" -maxdepth 1 -type f -name 'blood-rdp*.deb' | sort
}

case "$format" in
    rpm) build_rpm ;;
    deb) build_deb ;;
esac
