import os
import pty
import subprocess
import sys
import tempfile
import time
import wave
from pathlib import Path


with tempfile.TemporaryDirectory(prefix="aqua-disconnect-test-") as directory:
    with wave.open(str(Path(directory) / "song.wav"), "wb") as audio:
        audio.setnchannels(1)
        audio.setsampwidth(2)
        audio.setframerate(8000)
        audio.writeframes(b"\0\0" * 8000 * 5)
    bus = subprocess.Popen(["dbus-daemon", "--session", "--nofork", "--print-address=1"],
                           stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
    address = bus.stdout.readline().strip()
    master, slave = pty.openpty()
    environment = os.environ.copy()
    environment.update(HOME=directory, XDG_CACHE_HOME=directory, XDG_CONFIG_HOME=directory,
                       DBUS_SESSION_BUS_ADDRESS=address, SDL_AUDIODRIVER="dummy", SDL_VIDEODRIVER="dummy")
    player = subprocess.Popen([sys.argv[1], directory], stdin=slave, stdout=subprocess.DEVNULL,
                              stderr=subprocess.DEVNULL, env=environment)
    os.close(slave)
    try:
        deadline = time.monotonic() + 15
        while time.monotonic() < deadline:
            result = subprocess.run([
                "gdbus", "call", "--session", "--dest", "org.mpris.MediaPlayer2.aqua",
                "--object-path", "/org/mpris/MediaPlayer2", "--method",
                "org.freedesktop.DBus.Properties.Get", "org.mpris.MediaPlayer2.Player", "PlaybackStatus",
            ], env=environment, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            if result.returncode == 0:
                break
            if player.poll() is not None:
                raise AssertionError("player exited during startup")
            time.sleep(0.1)
        else:
            raise AssertionError("media session did not start")
        bus.terminate()
        bus.wait(timeout=5)
        time.sleep(1)
        if player.poll() is not None:
            raise AssertionError("player exited when D-Bus disconnected")
        os.write(master, b"q")
        assert player.wait(timeout=5) == 0
        print("Linux D-Bus disconnect test passed")
    finally:
        if player.poll() is None:
            player.terminate()
            player.wait(timeout=5)
        if bus.poll() is None:
            bus.terminate()
            bus.wait(timeout=5)
        os.close(master)
