"""Verify the macOS installer without installing anything on the host."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def main():
    package = Path(sys.argv[1]).resolve()
    with tempfile.TemporaryDirectory(prefix="virtual-decklink-package-test-") as temporary:
        expanded = Path(temporary) / "expanded"
        subprocess.run(["pkgutil", "--expand-full", str(package), str(expanded)], check=True)
        payloads = [path for path in expanded.rglob("Payload") if path.is_dir()]
        assert len(payloads) == 1, payloads
        root = payloads[0]
        scripts = root.parent / "Scripts"
        assert (scripts / "preinstall").is_file()
        assert (scripts / "lifecycle.sh").is_file()
        assert (scripts / "confirm-replacement.applescript").is_file()
        subprocess.run(["osacompile", "-o", str(Path(temporary) / "confirm.scpt"),
                        str(scripts / "confirm-replacement.applescript")], check=True)
        player = root / "usr/local/bin/virtual-decklink"
        framework = root / "Library/Frameworks/DeckLinkAPI.framework"
        share = root / "usr/local/share/virtual-decklink"
        assert player.is_file() and os.access(player, os.X_OK)
        assert (share / "SDL3-LICENSE.txt").is_file()
        assert (share / "lifecycle.sh").is_file()
        assert framework.is_dir()
        result = subprocess.run([str(player), "--help"], capture_output=True, text=True, check=True)
        assert "Usage: virtual-decklink " in result.stdout, result.stdout
        subprocess.run(["codesign", "--verify", "--strict", str(player)], check=True)
        subprocess.run(["codesign", "--verify", "--strict", str(framework)], check=True)
        libraries = subprocess.check_output(["otool", "-L", str(player)], text=True)
        assert "libSDL" not in libraries and "libDeckLinkAPI" not in libraries, libraries

        sentinel = root / "usr/local/bin/unrelated-tool"
        sentinel.write_text("Keep this file\n")
        subprocess.run(["bash", str(share / "uninstall.sh")], check=True,
                       env=dict(os.environ, VIRTUAL_DECKLINK_ROOT=str(root)))
        assert not player.exists()
        assert not framework.exists()
        assert not share.exists()
        assert sentinel.is_file()
    subprocess.run(["bash", str(Path(__file__).with_name("installer_lifecycle_test.sh"))], check=True)
    print("Installer framework/player payload, static SDL linkage and uninstall checks passed")


if __name__ == "__main__":
    main()
