import os
import pty
import subprocess
import sys
import tempfile
import time
import wave
from pathlib import Path


def call(method, *arguments):
    return subprocess.check_output([
        "gdbus", "call", "--session", "--dest", "org.mpris.MediaPlayer2.aqua",
        "--object-path", "/org/mpris/MediaPlayer2", "--method", method, *arguments,
    ], text=True, stderr=subprocess.DEVNULL).strip()


def wait_for_property(name, expected):
    deadline = time.monotonic() + 15
    while time.monotonic() < deadline:
        try:
            result = call("org.freedesktop.DBus.Properties.Get",
                          "org.mpris.MediaPlayer2.Player", name)
            if expected in result:
                return result
        except subprocess.CalledProcessError:
            pass
        time.sleep(0.1)
    raise AssertionError(f"{name} did not contain {expected!r}")


with tempfile.TemporaryDirectory(prefix="aqua-media-test-") as directory:
    root = Path(directory)
    for name in ("first.wav", "second.wav"):
        with wave.open(str(root / name), "wb") as audio:
            audio.setnchannels(1)
            audio.setsampwidth(2)
            audio.setframerate(8000)
            audio.writeframes(b"\0\0" * 8000 * 30)
    invalid_path = os.fsencode(directory) + b"/z\xff.wav"
    with os.fdopen(os.open(invalid_path, os.O_WRONLY | os.O_CREAT, 0o600), "wb") as stream:
        with wave.open(stream, "wb") as audio:
            audio.setnchannels(1)
            audio.setsampwidth(2)
            audio.setframerate(8000)
            audio.writeframes(b"\0\0" * 8000 * 30)
    master, slave = pty.openpty()
    environment = os.environ.copy()
    environment.update(HOME=directory, XDG_CACHE_HOME=directory, XDG_CONFIG_HOME=directory,
                       SDL_AUDIODRIVER="dummy", SDL_VIDEODRIVER="dummy")
    player = subprocess.Popen([sys.argv[1], directory], stdin=slave, stdout=subprocess.DEVNULL,
                              stderr=subprocess.DEVNULL, env=environment)
    os.close(slave)
    monitor = None
    try:
        wait_for_property("PlaybackStatus", "Stopped")
        properties = call("org.freedesktop.DBus.Properties.GetAll", "org.mpris.MediaPlayer2.Player")
        assert "PlaybackStatus" in properties and "Metadata" in properties
        monitor = subprocess.Popen([
            "gdbus", "monitor", "--session", "--dest", "org.mpris.MediaPlayer2.aqua",
            "--object-path", "/org/mpris/MediaPlayer2",
        ], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
        time.sleep(0.3)
        call("org.mpris.MediaPlayer2.Player.Play")
        wait_for_property("PlaybackStatus", "Playing")
        first = wait_for_property("Metadata", "first")
        call("org.mpris.MediaPlayer2.Player.Next")
        second = wait_for_property("Metadata", "second")
        assert first != second
        call("org.mpris.MediaPlayer2.Player.Pause")
        wait_for_property("PlaybackStatus", "Paused")
        call("org.mpris.MediaPlayer2.Player.PlayPause")
        wait_for_property("PlaybackStatus", "Playing")
        call("org.mpris.MediaPlayer2.Player.Previous")
        wait_for_property("Metadata", "first")
        call("org.mpris.MediaPlayer2.Player.Stop")
        wait_for_property("PlaybackStatus", "Stopped")
        call("org.mpris.MediaPlayer2.Player.Next")
        call("org.mpris.MediaPlayer2.Player.Next")
        call("org.mpris.MediaPlayer2.Player.Next")
        wait_for_property("Metadata", "Unknown track")
        monitor.terminate()
        signals = monitor.communicate(timeout=5)[0]
        assert "PropertiesChanged" in signals and "PlaybackStatus" in signals and "Metadata" in signals
        print("Linux MPRIS smoke test passed")
    finally:
        if monitor and monitor.poll() is None:
            monitor.terminate()
            monitor.wait(timeout=5)
        os.write(master, b"q")
        try:
            player.wait(timeout=5)
        except subprocess.TimeoutExpired:
            player.terminate()
            player.wait(timeout=5)
        os.close(master)
