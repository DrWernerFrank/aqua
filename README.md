# ♬ aqua

A tiny, fast terminal music player with a shared C codebase for Linux and
Windows, — it shells out to **ffplay** for audio and uses
**ffprobe** for track lengths. Minimal aqua/black/gray interface.

```
  ♬ AQUA   1024 tracks
  ▶ Bonobo - Kerala                          3:54
    Bonobo - Kong                            4:41
    Boards of Canada - Roygbiv               2:31
  ...
  ─────────────────────────────────────────────────
  PLAYING  Bonobo - Kerala
   1:12 ████████████░░░░░░░░░░░░░░░░  3:54
  ↑↓ move  ↵/space play/pause  n/b next/prev  ←→ seek  -/+ vol  s shuffle  r repeat  q quit
```

## Features

- Recursively scans a folder for audio (`mp3 flac ogg wav m4a aac opus wma ...`)
- **Reads tags** (title, artist, album, track number)
- **Drag and drop** songs, folders or `.m3u8` playlists onto the window: they
  are added and remembered. Files stay where they are
- **Any number of music folders**, added and removed while the music plays
- **Playlists**, kept as ordinary `.m3u8` files, plus **Favorites** (`f`) and
  "play this next" (`Shift-N`)
- **Tracks / Albums / Folders / Artists / Playlists tabs** (`Tab` to cycle): a
  flat track list (sorted by title, artist, newest file or length), an Albums
  browser (open an album to see its tracks in track-number order), a Folders
  browser (your library as it sits on disk, tracks in filename order), an
  Artists browser (an artist's tracks by album then track), and your playlists.
  Untagged files fall back to their containing folder name as the album
- **Picks up where you left off**: the song and position are remembered
- **Oscilloscope tab** *(experimental — off until you switch it on in
  Settings)* — the playing track drawn live in braille dots: waveform, stereo
  (left over right) or X-Y, with trigger and auto gain
- **Settings tab** — the music folders, accent, background and text colors by color code
  (`#rrggbb` hex or a `0`-`255` palette index, previewed live as you type),
  seek and volume step sizes, the tab to start on, and the oscilloscope's
  options; all remembered between
  runs, along with shuffle and repeat
- Play / pause (a true pause: `SIGSTOP`/`SIGCONT` on Linux, thread-suspend on
  Windows), next / previous, seek
- **Headphone and keyboard media buttons**: play/pause, next and previous work
  in the background through Windows media sessions or Linux MPRIS. The desktop
  chooses which player receives media commands. On Linux this requires a
  desktop session with D-Bus and the GLib/GIO runtime libraries; playback
  still works without them.
- **Volume without dropouts** — applied live, in place: through `pactl`,
  `wpctl` or `amixer` on Linux (the first that answers), and through the
  Windows Core Audio per-app session on Windows. `+`/`-` never restart
  playback when a live backend exists; without one, the track is restarted
  *once* after you stop pressing the key (not once per key repeat), and a
  change made while paused is applied on resume
- **Shuffle** and **repeat** (off / all / one)
- **Crossfade** - up to 10 s between tracks, on both platforms
- **Custom keybinds** — every action can be moved to a key of your choosing,
  on both platforms; the built-in aliases keep working
- **Search** across title, artist, album and filename
- **Search to queue** (`Shift-Q`): preview library-wide matches, then append them to the queue
- **Track info** (`t`): title, artist, album, track number, duration and full path
- **Recently Played**: the last 50 distinct tracks, saved locally under Playlists
- **Sleep timer**: pause after 15, 30 or 60 minutes, or stop when the playing track ends
- **Flicker-free UI** — the screen is repainted as a diff (only the lines
  that changed, wrapped in synchronized updates), so an idle display emits
  nothing at all: no full-screen redraws, no flashing while tracks play
- **Metadata cache** — only new or modified files are re-probed, so large
  libraries open instantly; files ffprobe can't read are cached with an
  unknown duration so they aren't re-probed every launch either
- Tiny: one C player for both platforms, with an optional Linux media-session
  implementation loaded from the system GLib/GIO runtime
- **Compact library storage** — repeated names (artist, album, folder) are
  stored once and shared, and the cache is released after startup

### Lyrics

Place a UTF-8 sidecar beside the audio, for example `Kerala.lrc` beside
`Kerala.flac`. Aqua follows its line timestamps, including repeated
timestamps and the LRC offset tag. If the sidecar has no usable timed lyrics,
Aqua looks for lyrics in the audio file’s format and stream tags.
During playback the current LRC line appears inside Aqua, below the song title.
The sung letters change color using enhanced LRC word timestamps when available.
For line-only LRC, Aqua estimates the highlight between adjacent line timestamps.
Pause freezes the highlight and seeking updates it immediately.

Embedded lyrics open automatically in a full-player reader, preserving the
stored text and stanza breaks. Use arrows, Page Up/Down, Home/End, or the
Windows mouse wheel to scroll. Esc returns to the library and L reopens the reader.

## Downloads

Get the latest Windows `aqua.exe` or Linux x86-64 tarball from the
[GitHub releases page](../../releases/latest). Both need `ffplay` and
`ffprobe` on `PATH`. The Linux release targets glibc 2.35 or newer; on older
systems, build from source using the instructions below.

## Requirements

- A C compiler (`cc`/`gcc`/MinGW-w64) and `make`
- [`ffmpeg`](https://ffmpeg.org/) — provides `ffplay` (playback),
  `ffprobe` (durations + tags) and `ffmpeg` itself (samples for the
  experimental oscilloscope)
- Linux only, optional: `pactl` (`pulseaudio-utils`), `wpctl` or `amixer`
  for live volume. Without any of them, a volume key restarts the track at
  its current position once the keys settle — a brief gap, but never a
  stutter chain
- Linux media buttons require a D-Bus desktop session and the GLib/GIO runtime
  libraries. Normal playback works without them.

On Debian/Ubuntu/Linux Lite:

```sh
sudo apt install build-essential ffmpeg
```

## Build & install (Linux)

```sh
make                 # builds ./aqua
make test            # runs the unit tests (crossfade, keybinds, settings)
make install         # installs to ~/.local/bin/aqua  (override PREFIX=...)
make dist            # packages dist/aqua-<version>-linux-x86_64.tar.gz
```

Make sure `~/.local/bin` is on your `PATH`.

### Linux release tarball

`make dist` builds `aqua` and packages it with its source, `Makefile`,
`README.md`, `LICENSE` and the Linux test sources as
`dist/aqua-<version>-linux-x86_64.tar.gz`. The version comes from the latest
git tag (`git describe --tags --abbrev=0`), or pass it explicitly:

```sh
make dist VERSION=v1.6.0
tar tzf dist/aqua-v1.6.0-linux-x86_64.tar.gz
```

The binary is built on the machine that runs `make dist`, so build the tarball
on the oldest distribution you want it to run on (glibc is the only
requirement; nothing else is linked).

## macOS

`brew install ffmpeg`, then `make && make install`. Delete moves files to the
Trash through Finder. Media keys are not supported, and since there is no
per-app volume backend, `-`/`+` restart the track at its position.

## Windows

The same **`aqua.c`** builds natively on Windows (no WSL, no Cygwin): the
POSIX platform layer is swapped at compile time for the Win32 Console API + VT
sequences, `CreateProcess` + Toolhelp thread-suspend (in place of
`fork`/`SIGSTOP`), `QueryPerformanceCounter`, and `_kbhit`/`ReadConsoleInputW`. The
metadata cache lives in `%LOCALAPPDATA%\aqua\library.tsv`. Volume is changed
live through the Windows Core Audio session of the running `ffplay` process,
so `+`/`-` never restart playback. That level is the one you see for
`ffplay.exe` in the Windows Volume Mixer; Windows remembers it between tracks
and runs, and aqua picks it up at startup instead of resetting it to 100%.

Every child process (`ffplay`, the optional scope decoder, `ffprobe`) is
placed in a Windows job object with `KILL_ON_JOB_CLOSE`, so closing aqua from
the window's **X**, Task Manager, or a crash takes the audio with it instead
of leaving an orphaned `ffplay` playing. Opening aqua a second time asks the
running copy to quit first (and waits for it).

```powershell
# Requirements: a MinGW-w64 gcc, plus ffmpeg on PATH (winget install Gyan.FFmpeg)
gcc -O2 -Wall -o aqua.exe aqua.c -lgdi32 -lruntimeobject -lole32 -luuid
.\aqua.exe "$env:USERPROFILE\Music"
```

Or run **`install-windows.ps1`** (in this repo) to build, install to
`%LOCALAPPDATA%\Programs\aqua`, and add an **aqua** entry to the Start Menu:

```powershell
powershell -ExecutionPolicy Bypass -File install-windows.ps1
```

Both platforms share the player source and metadata format; the Linux and Windows
caches are interchangeable, so a library scanned on one is instant on the
other (over a shared drive).

## Usage

On first launch, aqua shows a guide; reopen it from **Settings > Guide**.
Press `l` while a song plays to show or hide its lyrics (or close the lyrics
reader); the hint at the bottom appears only when the song has some. Change this shortcut under **Settings > Custom keybinds**.
Timed LRC files and timestamped embedded lyrics follow playback and highlight
the current line. Lyrics without timestamps remain manually scrollable.
Select a song and press `i` to enter the path to an LRC file; aqua copies it alongside
the song. An existing sidecar is preserved and must be removed or renamed
before importing another. Press `Delete` on a selected song and confirm with
`y` to move it to the system Trash or Recycle Bin.

```sh
aqua                 # play the current directory
aqua ~/Music         # play a specific folder (recurses into subfolders)
aqua ~/Music /mnt/x  # several folders, for this run
aqua song.mp3        # add a song to the library and play it
```

### Adding music

Drag files from your file manager onto the terminal window:

- **songs** are added to the library. While a playlist is open they are added to
  that playlist as well
- a **folder** becomes one of your music folders
- an **`.m3u` / `.m3u8`** file is imported as a playlist
- an **`.lrc`** file becomes the lyrics of the selected song

Nothing is copied or moved: aqua remembers where the files are. Dropped songs
are listed in `added.m3u8` next to the settings file; `x` on one in the Tracks
tab takes it out of the library again. Pasting a path does the same as dropping
it. (On Windows, a terminal running as administrator doesn't accept drops from
Explorer.)

**Settings → Music folders** lists the folders aqua plays, with the number of
songs in each: `a` adds one, `x` removes the selected one from the library. The
music keeps playing. The list is used whenever aqua starts without a folder
argument, or with the same argument it had when you saved it — so a Start Menu
shortcut or shell alias that always passes one folder keeps your choice. A
*different* folder on the command line still wins for that run. `Shift-R`
rescans the folders for new and deleted files.

### Controls

| Key            | Action                  |
|----------------|-------------------------|
| `↑` / `↓` `k`/`j` | move selection        |
| `Enter`        | play selected track     |
| `Space` / `p`  | play / pause            |
| `n` / `b`      | next / previous         |
| `←` / `→`      | seek back / forward (5s; see Settings) |
| `-` / `+`      | volume down / up        |
| `/`            | search / filter         |
| `Shift-Q`      | preview library-wide matches; `Enter` appends them to the queue |
| `t`            | show track info for the highlighted song; `Esc` goes back |
| `Tab` / `Shift-Tab` | next / previous tab  |
| `1`-`6`        | jump straight to a tab (`1`-`7` with the Scope tab on) |
| `s`            | toggle shuffle          |
| `r`            | repeat: off / all / one |
| `g` / `G`, `Home` / `End` | jump to top / bottom |
| `PgUp` / `PgDn`| move a page            |
| `a` / `Shift-A` | add the song / the whole list to a playlist (on an album, folder or artist: all of it) |
| `f`            | favorite, or not any more |
| `Shift-N`      | play this next (again: don't) |
| `u`            | the queue: `Enter` play, `Shift-N` up next, `Shift-J`/`Shift-K` reorder, `x` take out of the queue |
| `o`            | Tracks tab: sort by title / artist / newest file / length |
| `.`            | go to the playing song |
| `l` / `i`      | show lyrics / import an LRC file |
| `x`            | take a song out of the open playlist, or a dropped song out of the library |
| `Shift-R`      | rescan the music folders |
| `?`            | guide |
| `Delete`       | move the selected file to Trash after confirmation (in a playlist: same as `x`) |
| `q` / `Ctrl-C` | quit                    |

Every action in the table can also be reached with a key of your choosing, on
both platforms: see **Settings → Custom keybinds** below.

### Tabs

`Tab` cycles between **Tracks** (a flat list of every track), **Albums**,
**Folders**, **Artists**, **Playlists**, and **Settings** (`Shift-Tab` goes back, `1`-`6` jump
directly). Turning on the experimental oscilloscope adds a **Scope** tab just
before Settings (the number keys then run `1`-`7`). In the Albums/Folders/Artists tabs, `↑↓` move between entries and
`Enter` (or `→`) opens one — an album shows its tracks in track-number order, a
folder shows its files in filename order, an artist shows their tracks grouped
by album then track. `Esc` goes back to the list. `/` filters the
album/folder/artist/playlist list while browsing, tracks otherwise.

**The list you start a song from is the queue**: next/prev stay within that
album, artist or playlist, also while you look around in other tabs. A song you
found with a search is the exception, see [Search](#search).

### Playlists

Press `a` on any song and pick a playlist, or **+ New playlist**. In the
Playlists tab, `c` creates one, `e` renames, `x` deletes (the songs are kept)
and `Enter` opens it. Inside, `Shift-J` / `Shift-K` move the selected song and
`x` takes it out.

Playlists are `.m3u8` files in `~/.config/aqua/playlists` on Linux and
`%LOCALAPPDATA%\aqua\playlists` on Windows, so other players can open them and
files put there show up in aqua. A song whose file is missing (say, on a drive
that isn't connected) keeps its place and is marked `gone`.

**Recently Played** is a built-in list under Playlists. It shows the last 50 distinct tracks, newest first. Search it with `/` or press `Enter` on a track to replay it. History stays on this device and survives restarts.

### Scope (experimental)

**Off by default.** To turn it on, open Settings, move to **Experimental:
oscilloscope** and press `Enter`: the Scope tab appears just before Settings,
and its options are added to the Settings list. Switching it off (or **Reset
all settings**) removes both again. Experimental features may still change.

An oscilloscope for the playing track, drawn in braille dots (two by four
per character cell). `m` cycles the mode, `↑`/`↓` change the time span for Wave, Stereo and X-Y, and
the playback keys (`Space`, `n`/`b`, `←`/`→`, `-`/`+`, `s`, `r`) work as in a
track list.

| Mode | What it shows |
|------|---------------|
| **Wave** | left + right mixed into one trace |
| **Stereo** | left channel on top, right channel below |
| **X-Y** | left across, right up — a Lissajous / stereo-field picture |
| **Spectrum** | frequency bands from about 20 Hz to 20 kHz, left to right, on a fixed −60 to 0 dBFS scale |

X-Y redraws the last stretch of signal every frame as one smooth curve (a
spline through the samples), the newest part in the X color and the older tail
in the Y color. Two things keep it a line instead of a filled blob:

- **Smoothing** low-passes the signal first, so the beam follows the bass and
  mids in open loops instead of scribbling the treble over everything.
- The **wide** view plots what the speakers disagree on (L−R) across and what
  they share (L+R) up, each axis scaled to fill the screen. Ordinary music is
  nearly the same in both speakers, so the textbook **L/R** plot collapses onto
  one diagonal; wide opens it up. Switch to L/R (and smoothing off) for a true
  Lissajous figure, e.g. with test tones or oscilloscope music.

ffplay keeps the audio to itself, so while this tab is open a second, silent
`ffmpeg` decodes the same track to raw samples on a pipe, and aqua reads
exactly as much as the playback clock has advanced — the picture follows the
music through pause, seek and track changes. The decoder is stopped as soon as
you leave the tab, so the scope costs nothing when you aren't looking at it.

### Settings

The last tab. `↑↓` pick a row, `Enter` changes it, `←`/`→` step option rows.

| Setting | What it does |
|---------|--------------|
| **Music folders** | the folders aqua plays; `Enter` opens the list (see [Adding music](#adding-music)) |
| **Accent color** | highlight color (selection, progress bar, logo); default `44` |
| **Background color** | fills the whole UI; `default` keeps your terminal's own background |
| **Text color** | titles and other primary text; default `252` |
| **Seek step** | how far `←`/`→` jump: 5 / 10 / 15 / 30 / 60 seconds |
| **Volume step** | how much `-`/`+` change: 1 / 2 / 5 / 10 % |
| **Start on tab** | the tab aqua opens on: Tracks, Albums, Folders, Artists or Playlists |
| **Experimental: oscilloscope** | `off` by default; `on` adds the Scope tab and the Scope rows below |
| **Scope mode** | Wave / Stereo / X-Y / Spectrum (also `m` in the Scope tab) |
| **Scope time span** | how much time fits across the screen (in X-Y: how long a stretch is drawn, never less than two frames): 10 / 20 / 50 / 100 / 200 ms |
| **Scope gain** | `auto` scales the trace to fill the screen; or a fixed 1x / 2x / 4x / 8x |
| **Scope trigger** | `on` starts each sweep at a rising zero crossing so the wave holds still |
| **Scope style** | `braille` dots, or half `blocks` for fonts without braille glyphs |
| **Scope frame rate** | 15 / 30 / 60 fps |
| **Scope sync delay** | how far the picture trails the clock (0-500 ms); raise it if the picture runs ahead of the sound |
| **Scope X-Y view** | `wide` (L−R across, L+R up, each axis scaled to fit) or `L/R` (left across, right up, true shape) |
| **Scope X-Y smoothing** | low-pass before drawing: off / light / medium / heavy |
| **Scope X color (left)** | color code for the wave, the left channel in Stereo, and the newest part of the X-Y curve; `default` follows the accent |
| **Scope Y color (right)** | color code for the right channel in Stereo and the X-Y tail; `default` follows the accent |
| **Crossfade** | `off`, or 1 / 2 / 3 / 5 / 8 / 10 seconds: the next track starts over the end of the current one. Tracks of unknown length or shorter than twice the setting are not crossfaded |
| **Sleep timer** | `off`, `end of track`, 15, 30 or 60 minutes. `Enter` or `←`/`→` cycles options. Timed modes pause playback; `end of track` stops before repeat, crossfade or auto-advance and is canceled if you change tracks manually. The timer resets when Aqua closes. |
| **Custom keybinds** | `Enter` opens the keybind editor |
| **Reset all settings** | back to the defaults above (the music folders are kept) |

Colors are typed as a code:

- `#rrggbb` (or `rrggbb`, or short `#rgb`) — a true-color hex code, e.g. `#ff8800`
- `0`-`255` — an index into the terminal's 256-color palette
- `default` — that color's default

The whole UI previews the color as soon as the code is valid; `Enter` keeps it,
`Esc` cancels. Shuffle and repeat are remembered between runs as well.
Everything is saved to `~/.config/aqua/settings` on Linux and
`%LOCALAPPDATA%\aqua\settings` on Windows. Playback keys (`Space`, `n`/`b`,
`-`/`+`) keep working in this tab.

### Custom keybinds

**Settings → Custom keybinds**, then `Enter`. The editor lists every action
with its key. `↑↓` pick an action, `Enter` then press the key you want,
`Backspace` restores the default, `Esc` goes back to Settings. Changing an
action to a key another action uses swaps the two. Everything is saved to
`~/.config/aqua/settings` (Linux) or `%LOCALAPPDATA%\aqua\settings` (Windows)
and applies everywhere: the new key performs the action in any tab, and the
built-in aliases (`j`/`k`, `p`, `=`, `_`, `g`/`G`, `Home`/`End`, `PgUp`/`PgDn`)
keep working as well.

### Search

Press `/` and type to filter the list live (case-insensitive, matches anywhere
in the track name). While searching: `↑`/`↓` move through results, `Enter`
plays the highlighted match and keeps the filter, `Esc` clears it. With a
filter active, `Esc` in normal mode clears it too.

**Searching the list you are playing from narrows the queue too:** while the
filter is active, next/prev (and auto-advance and shuffle) move only through the
matching tracks. Clear it, or go to another tab, and the queue returns to the
whole list.

**After playing a search result, next follows the screen:** once you are out of
the search, next/prev go on in the list you are looking at - all tracks, or the
album, folder or playlist you open - and from then on stay with that list.
`Esc` puts the highlight on the playing song.

**To build a queue instead**, press `Shift-Q` from any tab or the queue. Type a search to preview matches across the entire library. `Enter` appends matches not already queued, in Tracks sort order, without interrupting playback. `Esc` cancels. Before playback starts, the first confirmed search creates the queue; press `Space` to start it or `u` to inspect it.

### Crossfade

The next track starts in its own `ffplay` while the current one fades out; the
system volume is never touched. **Linux** passes `afade` filters to `ffplay`,
**Windows** ramps the Core Audio session volume of each process.

## How it works

- Playback is an `ffplay -nodisp -autoexit` child process. Pause suspends it
  (`SIGSTOP`/`SIGCONT` on Linux, thread suspend/resume on Windows);
  next/seek replace it. The crossfade is handed to `ffplay` (a filter chain
  on Linux, a volume ramp on Windows), so they never add a second decoder.
  `Ctrl-C` and terminal close quit through the normal
  exit path: ffplay is stopped, the metadata cache is written, and the
  terminal is restored — no raw-terminal leftovers, no orphaned audio.
- Metadata (duration + title/artist/album/track) is read with `ffprobe`
  in the background, a few files at a time, and cached
  (`~/.cache/aqua/library.tsv` on Linux, `%LOCALAPPDATA%\aqua\library.tsv`
  on Windows), keyed by absolute path + modification time. ffprobe is
  executed directly with the path as a single argument — no shell sits in
  between, so filenames like `$(touch pwned).mp3` are just filenames — and
  text fields are escaped in the cache, so newlines or tabs in names can't
  corrupt it. Files ffprobe can't read are cached with duration `-1` and
  skipped on later runs too; if ffprobe itself is missing, nothing bogus is
  cached and the library is probed once ffmpeg is installed. Entries for
  files that were deleted from a music folder are dropped. Delete the
  cache file to have all tags read again.
- The list is grouped by album (or folder when untagged) and sorted by track
  number within each group; on the very first run the grouping settles as
  tags load, then stays instant.
- Rendering is a diff against a shadow of the screen: each `draw()` emits
  only the lines whose content changed, each positioned absolutely, bracketed
  in synchronized updates (`\033[?2026h/l`) so supporting terminals never show
  a partial frame. The shadow is kept as one 64-bit hash per line (a few KB),
  and output accumulates in a small chunk buffer — so even a full repaint
  never needs a whole-frame buffer. An unchanged screen writes zero bytes —
  while a track plays, only the elapsed-time and bar lines update, about
  twice a second total. Resizes repaint in place; the screen is blanked
  (`\033[2J`) exactly once, at startup, never mid-session.
- Memory is budgeted for large libraries. Track strings live in a bump
  allocator (one allocation per 64 KiB, no per-string heap headers), and
  folder/artist/album names are interned: a 10,000-track library with 500
  albums stores 500 album names, not 10,000 copies. The display name is
  derived from the path on demand, and the canonical cache key is computed
  in a stack buffer only when needed, so neither is stored per track. On
  startup the cache file is read into one buffer, parsed in place, and
  released as soon as its entries have been merged into the track list —
  a warm 5,000-track cache leaves no heap residue (the pages go straight
  back to the OS: `malloc`+`munmap` on Linux, `VirtualAlloc` on Windows).
- Volume is owned by whichever live backend answers at startup: ffplay's
  PulseAudio sink-input located by PID (`pactl`), the default sink
  (`wpctl`/`amixer`), or on Windows the Core Audio session of the ffplay
  process. On Linux a live backend keeps the ffplay stream itself at 100%
  software volume, so the level is never applied twice. If the stream hasn't
  registered yet (right after a track starts), the change is retried in the
  main loop rather than restarting.

## License

MIT — see [LICENSE](LICENSE).
