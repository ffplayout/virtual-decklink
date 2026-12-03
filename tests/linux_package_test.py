"""Install, upgrade and remove a native package in a disposable Linux container."""
import hashlib
import os
from pathlib import Path
import pty
import select
import subprocess
import sys
import time


def run(*args, **kwargs):
    return subprocess.run(list(map(str, args)), check=True, **kwargs)


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def selected():
    abi = "x86-64" if os.uname().machine == "x86_64" else "AArch64"
    for line in subprocess.check_output(["/sbin/ldconfig", "-p"], text=True).splitlines():
        if line.strip().startswith("libDeckLinkAPI.so ") and abi in line:
            return line.split(" => ")[1]
    return None


def probe_loader(emulator):
    code = 'import ctypes; lib=ctypes.CDLL("libDeckLinkAPI.so"); '
    if emulator:
        code += 'factory=lib.CreateDeckLinkIteratorInstance_0004; factory.restype=ctypes.c_void_p; assert factory()'
    else:
        code += 'assert lib.original_provider() == 1234'
    run(sys.executable, "-c", code)


def terminal_yes(command):
    pid, fd = pty.fork()
    if pid == 0:
        os.environ.pop("DEBIAN_FRONTEND", None)
        os.execvp(command[0], list(map(str, command)))
    data = b""
    replied = False
    reaped = False
    try:
        deadline = time.monotonic() + 60
        while time.monotonic() < deadline:
            if select.select([fd], [], [], 0.1)[0]:
                try:
                    chunk = os.read(fd, 65536)
                except OSError:
                    chunk = b""
                data += chunk
                if b"Type YES to continue" in data and not replied:
                    os.write(fd, b"YES\n")
                    replied = True
            child, status = os.waitpid(pid, os.WNOHANG)
            if child:
                reaped = True
                assert os.waitstatus_to_exitcode(status) == 0, data.decode(errors="replace")
                assert replied, data.decode(errors="replace")
                return
        raise AssertionError("Confirmation timed out: " + data.decode(errors="replace"))
    finally:
        os.close(fd)
        if not reaped:
            os.kill(pid, 9)
            os.waitpid(pid, 0)


def main():
    if os.uname().sysname != "Linux" or os.geteuid() != 0:
        raise SystemExit("Run only inside a disposable Linux container as root")
    package = Path(sys.argv[1]).resolve()
    producer = Path(sys.argv[2]).resolve()
    upgrade = Path(sys.argv[3]).resolve() if len(sys.argv) > 3 else None
    deb = package.suffix == ".deb"
    env = dict(os.environ, DEBIAN_FRONTEND="noninteractive")
    ours = "/usr/lib/virtual-decklink/libDeckLinkAPI.so"
    config = Path("/etc/ld.so.conf.d/00-virtual-decklink.conf")
    backup = Path("/var/lib/virtual-decklink/backup")
    if deb:
        run("apt-get", "update")
        run("apt-get", "install", "-y", "--no-install-recommends", "python3", "gcc", "libc6-dev", "debconf-utils", env=env)
    else:
        run("dnf", "install", "-y", "python3", "gcc", "glibc-devel")

    def install():
        if deb:
            run("apt-get", "install", "-y", "--no-install-recommends", package, env=env)
        else:
            run("dnf", "install", "-y", "--nogpgcheck", "--setopt=install_weak_deps=False", package)

    def remove():
        run(*(["dpkg", "--purge", "virtual-decklink"] if deb else ["rpm", "-e", "virtual-decklink"]))

    def reinstall(path):
        run(*(["dpkg", "-i", str(path)] if deb else ["rpm", "-Uvh", "--replacepkgs", "--nosignature", str(path)]), env=env)

    def install_with_consent():
        if deb:
            run("debconf-set-selections", input=b"virtual-decklink virtual-decklink/replace-provider boolean true\n")
            run("dpkg", "-i", package, env=env)
        else:
            terminal_yes(["rpm", "-Uvh", "--nosignature", package])

    # Fresh installation needs no consent because there is no existing provider.
    assert selected() is None, "Test image already contains DeckLink"
    install()
    assert selected() == ours
    probe_loader(True)
    run("/usr/bin/virtual-decklink", "--help")
    libraries = subprocess.check_output(["ldd", "/usr/bin/virtual-decklink"], text=True)
    assert "not found" not in libraries and "libSDL" not in libraries and "libDeckLinkAPI" not in libraries, libraries
    run("python3", Path(__file__).with_name("player_test.py"), "/usr/bin/virtual-decklink", producer)
    run("/usr/sbin/virtual-decklink-setup", "disable")
    # Simulate the legacy disabled state, which had no persisted marker.
    if upgrade is not None:
        (backup.parent / "disabled").unlink()
    reinstall(upgrade or package)
    assert not config.exists() and selected() is None
    run("/usr/sbin/virtual-decklink-setup", "status")
    run("/usr/sbin/virtual-decklink-setup", "enable")
    assert selected() == ours
    remove()
    assert not config.exists() and not Path(ours).exists()

    # A real ELF provider exercises the actual ldconfig search order.
    original = Path("/usr/local/lib/vdl-test-original/libDeckLinkAPI.so")
    original.parent.mkdir(parents=True, exist_ok=True)
    run("gcc", "-shared", "-fPIC", "-x", "c", "-Wl,-soname,libDeckLinkAPI.so", "-o", original, "-",
        input=b"int original_provider(void) { return 1234; }\n")
    original_config = Path("/etc/ld.so.conf.d/10-vdl-test-original.conf")
    original_config.write_text(str(original.parent) + "\n")
    run("/sbin/ldconfig")
    original_digest = digest(original)
    assert selected() == str(original)

    # Unattended replacement must fail, leaving the original selected and unchanged.
    command = ["dpkg", "-i", str(package)] if deb else ["rpm", "-Uvh", "--nosignature", str(package)]
    rejected = subprocess.run(command, env=env, stdin=subprocess.DEVNULL, capture_output=True, text=True)
    assert rejected.returncode != 0, rejected.stdout + rejected.stderr
    assert not config.exists() and not backup.exists()
    assert selected() == str(original) and digest(original) == original_digest

    install_with_consent()
    assert selected() == ours and digest(original) == original_digest
    probe_loader(True)
    assert backup.is_dir()
    snapshot_digest = digest(backup / "provider-1.so")

    # An in-place upgrade/reinstall must not prompt again or overwrite the backup.
    reinstall(package)
    assert selected() == ours and digest(backup / "provider-1.so") == snapshot_digest
    run("/usr/sbin/virtual-decklink-setup", "disable")
    reinstall(upgrade or package)
    assert not config.exists() and selected() == str(original)
    assert digest(backup / "provider-1.so") == snapshot_digest
    terminal_yes(["/usr/sbin/virtual-decklink-setup", "enable"])
    assert selected() == ours
    remove()
    assert selected() == str(original) and digest(original) == original_digest
    probe_loader(False)
    assert not backup.exists() and not config.exists()
    # A damaged recovery copy must not trap the user in an activated installation.
    install_with_consent()
    with (backup / "provider-1.so").open("ab") as damaged:
        damaged.write(b"damaged")
    run("/usr/sbin/virtual-decklink-setup", "disable")
    assert not config.exists() and selected() == str(original)
    reinstall(upgrade or package)
    assert not config.exists() and selected() == str(original)
    remove()
    assert selected() == str(original) and digest(original) == original_digest
    assert backup.is_dir() and not config.exists()
    assert not (backup.parent / "disabled").exists()
    print("Package consent, backup, enabled/disabled upgrades and damaged-backup removal passed")


if __name__ == "__main__":
    main()
