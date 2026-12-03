#!/usr/bin/env python3
"""Build native DEB/RPM packages. Payloads never own Blackmagic's library paths."""
import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

REPO = Path(__file__).resolve().parent.parent


def run(*args, **kwargs):
    return subprocess.run(list(map(str, args)), check=True, **kwargs)


def script(body):
    common = (REPO / "packaging/linux/lifecycle.sh").read_text()
    return "#!/bin/bash\nset -euo pipefail\n" + common + "\nvdl_linux_paths /\n" + body + "\n"


def write(path, text, mode=0o644):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text)
    path.chmod(mode)


def payload(root):
    files = {
        "build/libDeckLinkAPI.so": "usr/lib/virtual-decklink/libDeckLinkAPI.so",
        "build/virtual-decklink": "usr/bin/virtual-decklink",
        "packaging/linux/lifecycle.sh": "usr/lib/virtual-decklink/lifecycle.sh",
        "packaging/linux/virtual-decklink-setup": "usr/sbin/virtual-decklink-setup",
        "build/SDL3-LICENSE.txt": "usr/share/licenses/virtual-decklink/SDL3-LICENSE.txt",
        "LICENSE": "usr/share/licenses/virtual-decklink/LICENSE",
        "THIRD_PARTY_NOTICES.md": "usr/share/doc/virtual-decklink/THIRD_PARTY_NOTICES.md",
        "README.md": "usr/share/doc/virtual-decklink/README.md",
    }
    for source, target in files.items():
        dest = root / target
        dest.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(REPO / source, dest)
        dest.chmod(0o755 if target.endswith((".so", "/virtual-decklink", "-setup")) else 0o644)
    shutil.copyfile(REPO / "LICENSE", root / "usr/share/doc/virtual-decklink/copyright")


def deb(root, work, version, out):
    architecture = subprocess.check_output(["dpkg", "--print-architecture"], text=True).strip()
    (work / "debian").mkdir(exist_ok=True)
    (root / "DEBIAN").mkdir()
    write(work / "debian/control", "Source: virtual-decklink\nSection: video\nPriority: optional\nMaintainer: Virtual DeckLink contributors <noreply@ffplayout.org>\n\nPackage: virtual-decklink\nArchitecture: any\nDescription: Virtual DeckLink device and IPC player\n")
    dependencies = subprocess.check_output([
        "dpkg-shlibdeps", "-O", "-e" + str((root / "usr/bin/virtual-decklink").relative_to(work)),
        "-e" + str((root / "usr/lib/virtual-decklink/libDeckLinkAPI.so").relative_to(work))], cwd=work, text=True)
    depends = next(line.split("=", 1)[1] for line in dependencies.splitlines() if line.startswith("shlibs:Depends="))
    write(root / "DEBIAN/control", f"""Package: virtual-decklink
Version: {version}
Architecture: {architecture}
Section: video
Priority: optional
Maintainer: Virtual DeckLink contributors <noreply@ffplayout.org>
Homepage: https://github.com/ffplayout/virtual-decklink
Pre-Depends: bash, libc-bin, coreutils, diffutils, awk, debconf (>= 0.5) | debconf-2.0
Depends: {depends}
Recommends: libx11-6, libxext6, libxcursor1, libxfixes3, libxi6, libxrandr2, libxss1, libxtst6, libxrender1, libxkbcommon0, libwayland-client0, libwayland-cursor0, libwayland-egl1, libegl1, libgl1, libasound2 | libasound2t64, libpulse0
Description: Virtual DeckLink device and standalone SDL3 IPC player
 Provides DeckLink test input and an IPC output viewer for compatible applications.
 Global activation asks before taking precedence over an existing DeckLink provider.
""")
    shutil.copyfile(REPO / "packaging/linux/deb-templates", root / "DEBIAN/templates")
    pre = r'''case ${1:-} in
install|upgrade)
    # debconf's shell module intentionally reads unset frontend variables.
    set +u
    source /usr/share/debconf/confmodule
    db_x_loadtemplatefile "$(dirname "$0")/templates" virtual-decklink
    vdl_confirm_provider() {
        db_fset virtual-decklink/replace-provider seen false
        db_input critical virtual-decklink/replace-provider || true
        db_go || return 1
        db_get virtual-decklink/replace-provider
        local approved=$RET
        db_set virtual-decklink/replace-provider false
        [[ $approved == true ]]
    }
    vdl_linux_prepare_install "$1"
    db_stop
    ;;
esac'''
    write(root / "DEBIAN/preinst", script(pre), 0o755)
    write(root / "DEBIAN/postinst", script('case ${1:-} in configure) vdl_linux_configure ;; abort-remove|abort-deconfigure|abort-upgrade) : ;; esac'), 0o755)
    write(root / "DEBIAN/prerm", script('case ${1:-} in remove|deconfigure) vdl_linux_deactivate ;; esac'), 0o755)
    write(root / "DEBIAN/postrm", script('case ${1:-} in remove|purge) vdl_linux_cleanup ;; abort-install) vdl_linux_deactivate ;; esac'), 0o755)
    run("dpkg-deb", "--root-owner-group", "--build", root, out / f"virtual-decklink_{version}_{architecture}.deb")


def rpm(root, work, version, out):
    architecture = subprocess.check_output(["rpm", "--eval", "%{_arch}"], text=True).strip()
    # RPM expands percent signs even inside shell strings.
    def escaped(body):
        return script(body).replace("%", "%%")
    spec = f"""%global debug_package %{{nil}}
%global __provides_exclude_from ^/usr/lib/virtual-decklink/.*\\.so$
Name: virtual-decklink
Version: {version}
Release: 1
Summary: Virtual DeckLink device and standalone SDL3 IPC player
License: MIT AND Zlib
URL: https://github.com/ffplayout/virtual-decklink
Requires: grep
Requires(pre): bash, coreutils, diffutils, gawk, glibc
Requires(post): bash, coreutils, diffutils, gawk, glibc
Requires(preun): bash, coreutils, diffutils, gawk, glibc
Requires(postun): bash, coreutils, diffutils, gawk, glibc
Recommends: libX11, libXext, libXcursor, libXfixes, libXi, libXrandr, libXScrnSaver, libXtst, libXrender, libxkbcommon, wayland-libs, mesa-libEGL, mesa-libGL, alsa-lib, pulseaudio-libs

%description
DeckLink test input and IPC output viewer. Global activation explicitly asks
before taking precedence over an existing provider; original files stay intact.

%prep
%build
%install
mkdir -p "%{{buildroot}}"
cp -a "{root}/." "%{{buildroot}}/"

%pre -p /bin/bash
{escaped('if [[ $1 -gt 1 ]]; then vdl_linux_prepare_install upgrade; else vdl_linux_prepare_install install; fi')}
%post -p /bin/bash
{escaped('vdl_linux_configure')}
%preun -p /bin/bash
{escaped('if [[ $1 == 0 ]]; then vdl_linux_deactivate; fi')}
%postun -p /bin/bash
{escaped('if [[ $1 == 0 ]]; then vdl_linux_cleanup; else /sbin/ldconfig; fi')}

%files
/usr/bin/virtual-decklink
/usr/sbin/virtual-decklink-setup
/usr/lib/virtual-decklink
%license /usr/share/licenses/virtual-decklink/*
%doc /usr/share/doc/virtual-decklink/*
"""
    spec_path = work / "virtual-decklink.spec"
    write(spec_path, spec)
    run("rpmbuild", "-bb", "--define", f"_topdir {work}/rpm", "--define", f"_rpmdir {out}", spec_path)
    for package in (out / architecture).glob("*.rpm"):
        shutil.move(str(package), out / package.name)
    (out / architecture).rmdir()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("format", choices=("deb", "rpm"))
    parser.add_argument("--output", type=Path, default=REPO / "build/packages")
    args = parser.parse_args()
    if os.uname().sysname != "Linux":
        parser.error("Build Linux packages in a native Linux environment or container")
    version = (REPO / "VERSION").read_text().strip()
    if not re.fullmatch(r"[0-9]+(?:\.[0-9]+)+", version):
        parser.error("VERSION must be a numeric dotted release version")
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="virtual-decklink-package-") as temporary:
        work = Path(temporary)
        root = work / ("debian/virtual-decklink" if args.format == "deb" else "payload")
        payload(root)
        (deb if args.format == "deb" else rpm)(root, work, version, out)


if __name__ == "__main__":
    main()
