# Microsoft Store trailer

The Chudware trailer and everything needed to re-edit it. This branch holds only the
trailer. It shares no history with `master` and is never merged into it.

**Status:** this first cut (62 s, filmed on 0.3.10) is approved as a placeholder. The plan is a
better one with stronger showcase models for the 0.4.0 Store release. A new cut needs
Hunter's OK before it goes on the Store.

| Path | What it is |
|------|------------|
| `trailer.mp4`, `thumbnail.png` | The finished cut (1920x1080, 30 fps, stereo) and its Store thumbnail |
| `store/trailer-upload.mp4` | The same cut, under 10 MB, for uploading to Partner Center |
| `store/` (other files) | Microsoft Store listing for 0.4.0: description, what's new and two new screenshots of the real app |
| `steps/` | One still of the app per modeling step |
| `footage/` | App recordings, plus the intro and outro cards |
| `captions/` | Caption overlays |
| `music.flac` | The music, original to this trailer and made by `music.py` |
| `parts/` | The gearbox parts, assembly and machining jobs; open them in Chudware to film more |
| `cut.json` | The edit: which clip plays when, and how it is cropped. Written by `mkcut.py` |

You can use any video editor: take the clips, music and captions from the folders above.

## Rebuild with the scripts

Needs Python with Pillow and NumPy, an FFmpeg with NVENC, and an NVIDIA graphics card.
The scripts use the FFmpeg that Chudware installs on Windows, else the one on `PATH`; set
`FFMPEG` to use another. `caps.py` and `cards.py` also read the fonts and logo from a checkout
of `master`: set `CHUDWARE_REPO` to it.

```
python mkcut.py                    # turns steps/ into clips and writes cut.json
python edit.py                     # writes out/trailer.mp4
```

Only when you change them:

```
python caps.py                     # captions
python cards.py intro 3 42ECCE     # logo cards: name, seconds, color
python cards.py outro 9 42ECCE
python music.py                    # writes music.wav; convert it to music.flac
```

Cuts land on the beat: 112 BPM, so one bar is 2.14 s. `mkcut.py` places clips by bar number.

## Rules for a new cut

- Show the real app and real results. No mock-ups.
- Colors for titles and cards: turquoise `#42ECCE` and orange `#FF8A3D`. Purple is only the app's
  own dark mode.
- The logo is the tesseract alone.
- Use music that is original or licensed for commercial use.
- The Store needs stereo sound and a 1920x1080 thumbnail.
- Check every frame for private file names, accounts and paths. This repository is public.
