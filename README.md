# virtual-decklink

A virtual full-duplex DeckLink device for macOS and Linux. It provides the DeckLink ABI used
by the FFmpeg DeckLink driver (`IDeckLinkInput_v14_2_1` and `IDeckLinkOutput_v14_2_1`)
and by DaVinci Resolve. Input and output are available as the current SDK 16.x interfaces
(`IDeckLinkInput`, `IDeckLinkOutput`, including frames read through `IDeckLinkVideoBuffer`)
and as the v14.2.1, v11.5.1 (input), v11.4 (output) and v10.11 interfaces. It is plain C++17 and runs on its own. A viewer can attach to
the output over shared memory (see [Output viewer protocol](#output-viewer-protocol)).

| Direction (from the application's view) | Signal |
| --- | --- |
| DeckLink input | Colour bars in the selected 1080p mode, UYVY, with a running local clock (`HH:MM:SS:mmm`, white on black, lower third) and a 1 kHz stereo test tone |
| DeckLink output | Accepts the 1080p modes below and audio, converts it to UYVY and stereo PCM (48 kHz, 16 bit) and publishes it to an attached viewer. Without a viewer the data is discarded. |

Both directions support these progressive 1920x1080 modes:

| Frame rate | Exact rate | FFmpeg `-format_code` (input) |
| --- | --- | --- |
| 23.976 | 24000/1001 | `23ps` |
| 24 | 24/1 | `24ps` |
| 25 | 25/1 | `Hp25` |
| 29.97 | 30000/1001 | `Hp29` |
| 30 | 30/1 | `Hp30` |
| 50 | 50/1 | `Hp50` |
| 59.94 | 60000/1001 | `Hp59` |
| 60 | 60/1 | `Hp60` |

The host selects the mode through the DeckLink SDK. Video timestamps use the exact
fraction. Capture audio uses a continuous 48 kHz sample clock: at 29.97 fps, packets
contain 1601 or 1602 samples per channel, with continuous tone phase. These rates
do not add drop-frame timecode numbering. Interlaced modes are not implemented.

## Application compatibility

| Application | Direction (from the application's view) | Tested status |
| --- | --- | --- |
| OBS Studio | Read / DeckLink input | Tested with the emulator's test picture and audio. |
| ffplay | Read / DeckLink input | Tested with the emulator's test picture and audio. |
| FFmpeg | Write / DeckLink output | Tested. Output can be viewed and heard through the IPC player. |
| DaVinci Resolve | Write / DeckLink output | Recognizes the device and allows selecting it, but starting output currently freezes Resolve. |

Device detection in Resolve does not yet mean that playback/output works. The
freeze during output remains an unresolved compatibility issue.

## Build and test

You need Make and a C++17 compiler. The required DeckLink SDK
headers are included in `third_party/decklink-sdk`; see
[`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md). Set `SDK_ROOT=/path/to/sdk` to build
against a full SDK instead.

```sh
make
make test
```

The SDK test uses input and output at the same time. It checks the test signal, the
audio/video timestamps, the output callbacks and the data published to a viewer. The library is
written to `build/libDeckLinkAPI.dylib` (macOS) or `build/libDeckLinkAPI.so` (Linux).

## Connect FFmpeg

A custom FFmpeg build links the library directly. `make ffmpeg-sdk` stages a local copy
of the headers and replaces the SDK dispatcher in it. Use an FFmpeg source tree whose
DeckLink driver uses `IDeckLinkInput_v14_2_1` and `IDeckLinkOutput_v14_2_1`.

```sh
make ffmpeg-sdk
emu="$PWD"
cd /path/to/ffmpeg-source
./configure --enable-nonfree --enable-decklink \
  --extra-cflags="-I$emu/build/ffmpeg-sdk" \
  --extra-cxxflags="-I$emu/build/ffmpeg-sdk" \
  --extra-ldflags="-L$emu/build -Wl,-rpath,$emu/build" \
  --extra-libs=-lDeckLinkAPI
make -j4
```

FFmpeg should list `virtual-decklink` under `-sources decklink` and `-sinks decklink`.
This directly linked build does not require a framework at
`/Library/Frameworks/DeckLinkAPI.framework`.

An existing macOS FFmpeg built with Blackmagic's standard SDK dispatcher behaves
differently: the dispatcher first opens a bundle at that fixed system path.
`DYLD_FRAMEWORK_PATH="$PWD/build"` alone does not work if the system bundle is
absent, even when `build/DeckLinkAPI.framework` is valid. An earlier test of that
override succeeded with a system bundle still present; it did not demonstrate
operation without one. To leave the system path unused by the emulator, use the
directly linked FFmpeg build above. Coexistence through a search-path override
with Blackmagic's original installed still needs testing against the original.

This command receives the test signal and plays it back through the virtual device.

```sh
./ffmpeg -nostdin \
  -f decklink -format_code Hp25 -raw_format uyvy422 -i virtual-decklink \
  -t 2 -map 0:v:0 -map 0:a:0 -c:v wrapped_avframe -pix_fmt uyvy422 \
  -c:a pcm_s16le -ac 2 -f decklink -preroll 0.1 virtual-decklink
```

To play an existing clip, replace the DeckLink input with `-i clip.mov` and add
`-vf scale=1920:1080,fps=25 -ar 48000` to the output options if needed.

## Output viewer protocol

While an output is enabled, the emulator creates a POSIX shared-memory object
(`/virtual-decklink`, or the name in `DECKLINK_EMU_IPC`; `off` disables it). It holds the
newest video frames (UYVY 8 bit, 1920x1080) and a ring of stereo PCM16 audio at 48 kHz.
The current layout is protocol version 1. Audio reads use a sequence counter to
reject snapshots overwritten by a concurrent write. A reconnecting viewer skips audio that was
not copied while its heartbeat had expired. The layout and a reference reader and writer are in [`ipc/ipc.hpp`](ipc/ipc.hpp).
`frame_rate` is the numerator and `frame_rate_denominator` the denominator. The
denominator uses previously reserved padding, so the v1 header size and offsets
remain unchanged. A zero denominator from older producers is read as one.

The emulator never waits for a viewer. It copies frames and audio only while a viewer
calls `Reader::heartbeat()` at least every two seconds. Otherwise it just counts them.
Only one writer can own the shared-memory name, including within a single process; a second host keeps running without a
viewer (set `DECKLINK_EMU_IPC` to give it its own name). Each time an output is enabled it
creates a new object, so a viewer should check `Reader::producer_closed()` and reopen the
name when it turns true. The SDL player below consumes this protocol directly.

## Standalone SDL player

Build with a C++17 compiler, Make and CMake 3.24 or newer:

```sh
make player
./build/virtual-decklink
```

The first build downloads SDL 3.4.20 from its official release, verifies its SHA-256
and builds it statically. No installed SDL, FFmpeg or DeckLink SDK is needed by the
player. OS libraries remain dynamic. On Linux, install the development packages
for your desktop/audio backends before building, for example on Ubuntu:

```sh
sudo apt-get install build-essential cmake pkg-config \
  libx11-dev libxext-dev libxrandr-dev libxcursor-dev libxi-dev libxfixes-dev \
  libxss-dev libxtst-dev libxkbcommon-dev libwayland-dev wayland-protocols libegl-dev libasound2-dev libpulse-dev
```

For an offline build, extract that SDL release locally and pass
`PLAYER_CMAKE_FLAGS=-DFETCHCONTENT_SOURCE_DIR_SDL3=/absolute/path/to/SDL3` to Make.
Distribute `build/virtual-decklink` with `build/SDL3-LICENSE.txt`.

The player waits for output, displays the latest 1920x1080 UYVY frame with BT.709
colors and plays stereo PCM16 audio at 48 kHz. It reconnects when the producer
closes or dies. It is a live monitor: old video frames are skipped and audio
backlog is bounded to keep latency low, rather than providing frame-accurate A/V
synchronization. Only one viewer should use each IPC name.

Run the player in one terminal and a DeckLink-enabled FFmpeg in another. The
emulator loaded by FFmpeg must use the current IPC layout from this repository.
Start the installed player first:

```sh
virtual-decklink
```

For a local build, use `./build/virtual-decklink` instead. Check that FFmpeg sees
the emulator (`virtual-decklink` must appear in the output):

```sh
/usr/local/bin/ffmpeg -hide_banner -sinks decklink
```

Send ten seconds of an FFmpeg-generated 1080p25 test picture and a 1 kHz test tone:

```sh
/usr/local/bin/ffmpeg \
  -re -f lavfi -i "testsrc2=size=1920x1080:rate=25" \
  -re -f lavfi -i "sine=frequency=1000:sample_rate=48000" \
  -t 10 -map 0:v:0 -map 1:a:0 \
  -c:v wrapped_avframe -pix_fmt uyvy422 \
  -c:a pcm_s16le -ar 48000 -ac 2 \
  -f decklink -preroll 0.1 virtual-decklink
```

For 29.97 fps, use the exact `30000/1001` rate. FFmpeg selects the DeckLink
output mode from the video stream's frame rate:

```sh
/usr/local/bin/ffmpeg \
  -re -f lavfi -i "testsrc2=size=1920x1080:rate=30000/1001" \
  -re -f lavfi -i "sine=frequency=1000:sample_rate=48000" \
  -t 10 -map 0:v:0 -map 1:a:0 \
  -c:v wrapped_avframe -pix_fmt uyvy422 \
  -c:a pcm_s16le -ar 48000 -ac 2 \
  -f decklink -preroll 0.1 virtual-decklink
```

For 59.94 fps, replace `30000/1001` with `60000/1001`. To capture the emulator's
29.97 fps input test signal, select `-f decklink -format_code Hp29` before `-i`.

The player receives this output over IPC; it does not generate a test picture
itself. On Linux or with a custom FFmpeg build, replace `/usr/local/bin/ffmpeg`
with the path to your DeckLink-enabled executable. To send a clip with audio:

```sh
/usr/local/bin/ffmpeg -re -i clip.mp4 \
  -map 0:v:0 -map 0:a:0 -vf "scale=1920:1080,fps=25" \
  -c:v wrapped_avframe -pix_fmt uyvy422 \
  -c:a pcm_s16le -ar 48000 -ac 2 \
  -f decklink -preroll 0.1 virtual-decklink
```

Use `F` for fullscreen, `M` to mute and `Escape` or `Q` to quit. Options:

```sh
./build/virtual-decklink --shm /another-stream --fullscreen
./build/virtual-decklink --no-audio --seconds 10
```

`--shm` overrides `DECKLINK_EMU_IPC`; the default is `/virtual-decklink`. Give the
producer the same name through `DECKLINK_EMU_IPC`. The player receives the host's
output; the emulator's DeckLink input independently generates test bars and tone.
It also displays a retained valid frame when connecting to a paused producer.
Scheduled playback restarts append to the existing IPC timeline while video
output stays enabled, so both video and audio continue across Stop/Start.

`make test-player` checks real SDL texture uploads and audio queuing with dummy
drivers, producer restart/crash recovery and CLI handling. It needs Python 3 and
permission to create POSIX shared memory.

## Runtime, monitoring and real devices

The framework/library runs inside the process using it (OBS, FFmpeg or Resolve).
It has no separate process or background service. The SDL player is a separate
process. Merely installing the framework does not start capture or playback.

On macOS, monitor the host's PID in Activity Monitor or from Terminal. Replace
`12345` with the actual PID:

```sh
host_pid=12345
top -pid "$host_pid" -stats pid,command,cpu,mem,threads
vmmap -summary "$host_pid"
sample "$host_pid" 10 -file /tmp/virtual-decklink.sample.txt
```

These commands report the host's total usage. To attribute CPU time or heap
allocations specifically to the framework, attach Instruments to the host and
inspect CPU profiles or allocation stacks containing `DeckLinkAPI`, `emu_sink_*`
or the emulator's input/output methods. A profiling build with debug symbols
(`CXXFLAGS='-O2 -g -fno-omit-frame-pointer'`) makes the stacks easier to interpret.

Each active IPC output maps about 16.1 MiB for four video slots, the audio ring
and metadata. The host and player map the same shared pages. This is not a bound
on total memory: frame buffers, queued frames, conversions, SDL and GPU resources
are additional. At 1080p25, each full-frame UYVY copy moves about 104 MB/s. Without
a viewer heartbeat, IPC payload copies stop, while enabled input/output processing
and callbacks can still consume resources.

The macOS installer **replaces** Blackmagic's `DeckLinkAPI.framework` only after
explicit confirmation and a verified backup (see below). Our iterator
only exposes the virtual device and does not forward to the real driver. Apps
loading our framework therefore cannot enumerate real DeckLink devices through
it. The uninstaller restores the saved original framework. If Desktop Video is
reinstalled while the emulator is present, it may replace ours independently.
Keeping this framework installed is suitable for a dedicated emulator setup;
its global effect on DeckLink applications still applies after a reboot. A bug in
the emulator can hang or crash the host application. The known Resolve output
freeze remains unresolved.

On Linux, `make` produces `build/libDeckLinkAPI.so`; `make player` produces the SDL
binary. The Linux packages below can activate it globally. To use it only in an
intended process instead, for example with a DeckLink-enabled
FFmpeg built as described above:

```sh
LD_LIBRARY_PATH="$PWD/build${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
  /path/to/ffmpeg -sinks decklink
```

This applies when the application resolves the library through the loader's
search path; absolute paths and application-specific loading may require a
different setup. Other applications can continue using Blackmagic's library.
Replacing the system copy of `libDeckLinkAPI.so` would affect them too. The
emulator implements the DeckLink SDK API and creates no V4L2 or ALSA device.
POSIX shared memory is normally backed by `/dev/shm` on Linux, so containers need
enough space for it and access to their desktop/audio backends to run the player.

Use a distinct `DECKLINK_EMU_IPC` name for each producing application. With the
default name, the first writer owns the output and later writers run without IPC
publication. After a hard crash, shared memory can remain until a new producer
reclaims that name. Linux builds/tests are configured in CI; the local interactive
desktop tests were performed on macOS; Linux package/player tests use dummy SDL drivers.

## Linux DEB and RPM packages

The release workflow builds DEB packages on Ubuntu 22.04 and RPM packages on
Rocky Linux 9, for both **amd64/x86_64** and **arm64/aarch64**. Building on these
older baselines avoids requiring a newer glibc merely because the CI host is new.
The same artifacts are installed and removed in CI containers for Ubuntu 22.04
and 24.04, Debian 12 and 13, Rocky Linux 9 and 10, and Fedora 45. Tests cover the
SDL player, a refused replacement, explicit consent, backups and reinstalls.

Download the package matching your architecture from the release:

```sh
# Debian / Ubuntu
sudo apt install ./virtual-decklink_<version>_amd64.deb

# Rocky / Fedora (current RPM artifacts are unsigned)
sudo dnf install --nogpgcheck ./virtual-decklink-<version>-1.x86_64.rpm
```

Packages include `/usr/bin/virtual-decklink`, a statically linked SDL3, its license,
and the emulator at `/usr/lib/virtual-decklink/libDeckLinkAPI.so`. Recommended
dependencies supply the X11/Wayland and audio backends. A desktop session and an
audio device are still needed for normal playback. The release includes a
`SHA256SUMS` file; RPM signing keys are not configured by this repository.

If an existing DeckLink provider is detected, DEB uses a debconf question with
**No** as its default. RPM requires typing **YES** in a terminal; unattended
replacement is refused. Linux ELF libraries do not carry the macOS vendor
signature used by the macOS installer: any existing provider is treated conservatively and
requires consent. A byte-verified, checksummed recovery copy is stored under
`/var/lib/virtual-decklink/backup` after approval. Reinstalls retain the first copy.

Original provider files are **never moved or overwritten**, so they remain owned
by Blackmagic's package. Activation adds a managed loader configuration at
`/etc/ld.so.conf.d/00-virtual-decklink.conf` and runs `ldconfig`. It verifies that
the native loader cache selects our library; if not, activation is rolled back.
Applications opening an absolute library path may continue using that path.
Applications still need DeckLink SDK support. Flatpak/Snap or other sandboxed
applications may not see the host's library directory or loader configuration.

```sh
virtual-decklink-setup status
sudo virtual-decklink-setup disable  # restores the original loader selection
sudo virtual-decklink-setup enable   # asks again if a provider is present
```

An explicit `disable` is saved in `/var/lib/virtual-decklink/disabled`. Package
upgrades, in-place reinstalls and reconfiguration preserve that choice without asking to
activate the provider again. Use `enable` to change it explicitly. If a loader
cache update fails, the previous configuration and user preference are restored;
`status` also detects a mismatch between the config file and the cached provider.
Upgrades from older packages also preserve an absent loader configuration as
disabled, even when those packages did not yet write the preference marker.

Removing the package also deactivates it and restores the original provider
selection. Because the original files remain intact, this preserves newer
Desktop Video updates too. Recovery copies are deleted only if the corresponding
original files are still byte-identical; otherwise they remain for manual
recovery. Corrupt backups block activation, but do not prevent disabling or
uninstalling: the original provider files remain untouched and the damaged copy
is retained for manual recovery. Foreign loader configurations stop the operation.
No kernel module, systemd service, V4L2 device or ALSA device is installed.

```sh
sudo apt remove virtual-decklink    # Debian / Ubuntu
sudo dnf remove virtual-decklink    # Rocky / Fedora
```

To build natively on Linux, install the compiler, CMake 3.24+, Python 3, SDL build
dependencies and `dpkg-dev` or `rpm-build`, then run `make deb` or `make rpm`.
Outputs are written to `build/packages`. For disposable build containers,
`scripts/linux-package-build.sh` expects the source mounted at `/src` and an
output directory at `/out`; CI provides complete examples. The native package
integration test intentionally runs as root **inside a disposable container**.

## macOS installer

Download `virtual-decklink-<version>.pkg` from the
[releases](https://github.com/ffplayout/virtual-decklink/releases) and open it. The
installer places `DeckLinkAPI.framework` in `/Library/Frameworks`.

If an original Blackmagic framework exists, the installer verifies its signature
(Apple-certified Blackmagic Team ID `9ZGFBWLSYP`), warns about the global effect
on real devices and explicitly asks whether to continue. **Cancel is the default.**
Only after confirmation is the original copied, its signature and contents
verified, and the emulator installed globally. The original backup is stored at:

```text
/Library/Application Support/virtual-decklink/backup/DeckLinkAPI.framework
```

Emulator updates retain this backup. An unknown, unsigned or damaged framework
stops installation without replacement. A different original alongside an existing
backup also stops installation so neither original is overwritten. Without a GUI
session, an interactive terminal must confirm by typing `YES`; unattended
replacement of an original is refused.

The release installer also includes the SDL player at `/usr/local/bin/virtual-decklink`
and its license at `/usr/local/share/virtual-decklink/SDL3-LICENSE.txt`. Start it from
Terminal with `virtual-decklink`. SDL is linked statically; no separate SDL installation
is needed.

To uninstall, run the script the installer put on your Mac. It removes the framework,
the player, its license, the script itself and the package receipt. It restores
the saved Blackmagic framework, including its original bundle layout. If a
different framework is now at the target path, or the backup cannot be verified,
uninstall stops and preserves both rather than overwriting either. An interrupted
installation with a valid backup and no framework can also be recovered this way.
Originals deleted by older installers cannot be recovered without a pre-existing
backup; reinstall Desktop Video in that case.

```sh
sudo /usr/local/share/virtual-decklink/uninstall.sh
```

To build the installer yourself:

```sh
make pkg           # writes build/virtual-decklink-<version>.pkg
make test-pkg      # also verifies the payload and uninstall in a temporary directory
make uninstall-pkg # runs the uninstall script above
```

The release workflow builds and tests the player, signs both the framework and player,
then signs and notarizes the installer. A package you build yourself is unsigned,
so Gatekeeper asks for confirmation (right-click, Open).

## Test with DaVinci Resolve on macOS

`make test-framework` builds and tests the locally signed `build/DeckLinkAPI.framework`.
The test loads the framework with Core Foundation and finds the virtual device through
the iterator and the device notification.

Install it with the installer above, or copy the framework by hand. Quit Resolve
first. This command copies the framework only if none exists at the path Resolve uses.

```sh
dest=/Library/Frameworks/DeckLinkAPI.framework
if [ ! -e "$dest" ] && [ ! -L "$dest" ]; then
  sudo ditto build/DeckLinkAPI.framework "$dest"
else
  printf '%s\n' "A DeckLink framework already exists at the destination." >&2
fi
```

Restart Resolve and look for **Virtual DeckLink** under **Preferences → System → Video
and Audio I/O**. The emulator provides the v10.11 video interfaces that Resolve 21.1.2
queries and the v14.2.1 interfaces that FFmpeg uses. For video output it supports
the progressive 1080p modes listed above with UYVY or v210.

## License

This project is licensed under the [MIT License](LICENSE). The vendored Blackmagic
DeckLink SDK headers keep their own notices; see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
