# DeckLink SDK headers

Unmodified header files from the Blackmagic DeckLink SDK 16.6
(<https://www.blackmagicdesign.com/desktopvideo_sdk>), copyright Blackmagic Design.

| Directory | Used on |
| --- | --- |
| `Mac/include` | macOS |
| `Linux/include` | Linux |

Only the headers needed to build the adapter in `bridge/` are included. Each file keeps
its original licence notice. See [`THIRD_PARTY_NOTICES.md`](../../THIRD_PARTY_NOTICES.md) for
the licence terms.

To build against a complete SDK instead, set `SDK_ROOT=/path/to/sdk` (the directory
that contains `Mac/include` or `Linux/include`). To update these files, copy the headers
listed by `c++ -M` for `bridge/*.cpp` from a newer SDK and keep them unchanged.
