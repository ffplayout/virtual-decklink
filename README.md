# virtual-decklink

A virtual full-duplex DeckLink device for macOS and Linux. It provides the DeckLink ABI used
by the FFmpeg DeckLink driver (`IDeckLinkInput_v14_2_1` and `IDeckLinkOutput_v14_2_1`)
and by DaVinci Resolve. Input and output are available as the current SDK 16.x interfaces
(`IDeckLinkInput`, `IDeckLinkOutput`, including frames read through `IDeckLinkVideoBuffer`)
and as the v14.2.1, v11.5.1 (input), v11.4 (output) and v10.11 interfaces. It is plain C++17 and runs on its own. A viewer can attach to the
output over shared memory (see [Output viewer protocol](#output-viewer-protocol)).

| Direction (from the application's view) | Signal |
| --- | --- |
| DeckLink input | Colour bars in 1080p25 UYVY with a running local clock (`HH:MM:SS:mmm`, white on black, lower third) and a 1 kHz stereo test tone |
| DeckLink output | Accepts 1080p24/25 and audio, converts it to UYVY and stereo PCM (48 kHz, 16 bit) and publishes it to an attached viewer. Without a viewer the data is discarded. |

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
The layout and a reference reader and writer are in [`ipc/ipc.hpp`](ipc/ipc.hpp).

The emulator never waits for a viewer. It copies frames and audio only while a viewer
calls `Reader::heartbeat()` at least every two seconds. Otherwise it just counts them.
The viewer itself is not part of this repository yet.

## macOS installer

Download `virtual-decklink-<version>.pkg` from the
[releases](https://github.com/ffplayout/virtual-decklink/releases) and open it. The
installer places `DeckLinkAPI.framework` in `/Library/Frameworks`. A DeckLink framework
that is already installed, such as Blackmagic's, is moved to
`/Library/Frameworks/DeckLinkAPI.framework.backup-virtual-decklink`. The installer
refuses to run if that backup already exists, so it never overwrites it.

To uninstall, run the script the installer put on your Mac. It removes the framework,
restores the backup and forgets the package receipt.

```sh
sudo /usr/local/share/virtual-decklink/uninstall.sh
```

To build the installer yourself:

```sh
make pkg           # writes build/virtual-decklink-<version>.pkg
make uninstall-pkg # runs the uninstall script above
```

Without signing credentials the package is not signed or notarized, so Gatekeeper asks
for confirmation (right-click, Open). `scripts/package-macos.sh` signs and notarizes
when these variables are set:

| Variable | Purpose |
| --- | --- |
| `APPLE_CERTIFICATE`, `APPLE_CERTIFICATE_PASSWORD` | Base64 `.p12` with the Developer ID Application identity |
| `APPLE_SIGNING_IDENTITY` | Name or SHA-1 of that identity |
| `APPLE_INSTALLER_CERTIFICATE`, `APPLE_INSTALLER_CERTIFICATE_PASSWORD` | Developer ID Installer identity, unless it is already in the first `.p12` |
| `APPLE_API_KEY_ID`, `APPLE_API_PRIVATE_KEY`, `APPLE_ISSUER_ID` | App Store Connect API key for notarization |

The release workflow (`.github/workflows/release.yml`) builds, signs and notarizes the
installer and attaches it to the GitHub release when you push a `vX.Y.Z` tag. The
version comes from the `VERSION` file.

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
1080p24 and 1080p25 with UYVY or v210.

## License

This project is licensed under the [MIT License](LICENSE). The vendored Blackmagic
DeckLink SDK headers keep their own notices; see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
