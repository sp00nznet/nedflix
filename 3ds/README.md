# Nedflix for New 3DS / New 2DS XL

Browse the library and play video over the home network. The server transcodes
(`/api/video-transcode?profile=3ds`), so the 3DS only receives about 630 kbps:

- video: H.264 Baseline, 400x240 at 24fps, 440k, pre-rotated so MVD (the New 3DS hardware decoder) writes it straight to the top screen
- audio: separate IMA-ADPCM WAV stream, 24 kHz stereo, 192k, played through ndsp and used as the playback clock

Old 3DS / 2DS have no MVD and are not supported.

## Setup

1. On the server, set `LAN_TOKEN=<some secret>` in the environment and restart. Requests that carry
   `?token=` are then answered on the plain-HTTP port (3000) too, because the 3DS can't do the HTTPS cookie login.
   The token goes over your LAN in clear text, so it's for home use only.
2. On the SD card, create `sdmc:/3ds/nedflix.cfg`:
   ```
   server=192.168.1.10:3000
   token=<some secret>
   ```
3. Copy `nedflix.3dsx` to `sdmc:/3ds/`. Sound also needs `sdmc:/3ds/dspfirm.cdc` (DSP1).

Controls: list = D-pad, A open, B up a folder; playing = L/R or left/right to seek 30s, B back, START quit.

## Build

```
docker run --rm -v "<nedflix>:/w" -w /w/3ds devkitpro/devkitarm make
```

`tools/ima_check.c` checks the ADPCM decoder against ffmpeg (see the comment at its top).
