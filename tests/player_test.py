"""Exercise the real SDL playback path with dummy video/audio drivers."""
import os
from pathlib import Path
import re
import signal
import subprocess
import sys
import tempfile
import time


def main():
    player, producer = map(str, map(Path.resolve, map(Path, sys.argv[1:])))
    name = f"/vdl-player-test-{os.getpid()}"
    env = dict(os.environ, SDL_VIDEO_DRIVER="dummy", SDL_AUDIO_DRIVER="dummy",
               SDL_RENDER_DRIVER="software")
    with tempfile.TemporaryFile() as log:
        process = subprocess.Popen([player, "--shm", name], env=env, stderr=log)
        child = None

        def output():
            return os.pread(log.fileno(), 1024 * 1024, 0).decode()

        def wait_for(text, count=1):
            deadline = time.monotonic() + 6
            while time.monotonic() < deadline:
                if output().count(text) >= count:
                    return
                if process.poll() is not None:
                    break
                time.sleep(0.02)
            raise AssertionError(f"Missing {text!r} ({count})\n{output()}")

        try:
            wait_for("Waiting for IPC")
            # First connect, then reconnect after a clean producer shutdown.
            for connection in (1, 2):
                child = subprocess.Popen([producer, name])
                wait_for("Connected to producer", connection)
                assert child.wait(timeout=7) == 0
                child = None
                wait_for("Producer disconnected", connection)
            # A crashed producer never sets the closed flag. Detect its dead PID.
            child = subprocess.Popen([producer, name])
            wait_for("Connected to producer", 3)
            child.kill()
            child.wait(timeout=3)
            child = None
            wait_for("Producer disconnected", 3)
            child = subprocess.Popen([producer, name])
            wait_for("Connected to producer", 4)
            assert child.wait(timeout=7) == 0
            child = None
            wait_for("Producer disconnected", 4)
            process.send_signal(signal.SIGTERM)
            assert process.wait(timeout=5) == 0
            result = re.search(r"Played (\d+) video frames and (\d+) stereo audio samples", output())
            assert result and int(result[1]) >= 30 and int(result[2]) >= 48000, output()
            print(output(), end="")
        finally:
            if child is not None and child.poll() is None:
                child.kill()
                child.wait()
            if process.poll() is None:
                process.kill()
                process.wait()

    result = subprocess.run([player, "--shm", name, "--no-audio", "--seconds", "1"],
                            env=env, capture_output=True, text=True, timeout=5)
    assert result.returncode == 0, result.stderr
    result = subprocess.run([player, "--seconds", "-1"], capture_output=True, text=True)
    assert result.returncode != 0
    paused = subprocess.Popen([producer, name, "--paused"], stdout=subprocess.PIPE, text=True)
    try:
        assert paused.stdout.readline().strip() == "Paused producer ready"
        result = subprocess.run([player, "--shm", name, "--no-audio", "--seconds", "1"],
                                env=env, capture_output=True, text=True, timeout=5)
        assert result.returncode == 0 and "Played 1 video frames" in result.stderr, result.stderr
        assert paused.wait(timeout=5) == 0
    finally:
        paused.stdout.close()
        if paused.poll() is None:
            paused.kill()
            paused.wait()
    print("SDL player audio/video, reconnect, crash recovery, paused frame and CLI tests passed")


if __name__ == "__main__":
    main()
