# HLS Packaging for Moonlight Recordings

## Quick Start

```bash
./mkv-to-hls.sh ~/Movies/Moonlight\ Recordings/moonlight_2026-04-07_18-03-51.mkv
```

Output goes to a sibling `_hls` folder (e.g. `moonlight_2026-04-07_18-03-51_hls/`). You can also specify a custom output directory as a second argument.

## Why Two Passes?

Moonlight recordings are muxed with `ffmpeg -c:a aac`, which produces AAC encoder priming samples. These create a negative audio start time (-21ms) in the MKV, stored as an edit list when remuxed to MP4/fMP4. This negative offset causes audio to drop out after the first segment in most HLS players (including VLC).

The fix is a two-pass approach:

1. **Remux to a clean MP4** — re-encodes audio to AAC with `-avoid_negative_ts make_zero`, which normalizes timestamps so audio and video both start at 0. Video is copied, not re-encoded.
2. **Segment the clean MP4 into HLS** — pure copy of both streams into fMP4 segments. No re-encoding in this step.

## What the Script Does

**Step 1** — MKV to clean MP4:
```
ffmpeg -y -i input.mkv \
    -c:v copy -tag:v hvc1 \
    -c:a aac -b:a 192k -ac 2 \
    -avoid_negative_ts make_zero \
    _temp_clean.mp4
```

- `-c:v copy` — no video re-encoding
- `-tag:v hvc1` — required for HLS HEVC playback (signals parameter sets are in the sample entry, not inline)
- `-c:a aac -b:a 192k -ac 2` — re-encodes audio from the MKV's AAC to fresh AAC with clean timestamps
- `-avoid_negative_ts make_zero` — shifts timestamps so nothing starts before 0

**Step 2** — MP4 to HLS:
```
ffmpeg -y -i _temp_clean.mp4 \
    -c copy \
    -f hls \
    -hls_time 2 \
    -hls_list_size 0 \
    -hls_segment_type fmp4 \
    -hls_fmp4_init_filename "init.mp4" \
    -hls_segment_filename "segment_%04d.m4s" \
    playlist.m3u8
```

- `-c copy` — both audio and video are copied (no re-encoding)
- `-hls_segment_type fmp4` — fragmented MP4 segments (`.m4s`), not MPEG-TS. MPEG-TS segments had broken AAC headers (0 channels) when combined with HEVC video copy
- `-hls_time 2` — 2-second segments, matching the recording's IDR keyframe interval
- `-hls_list_size 0` — VOD playlist (all segments listed)

## Output Structure

```
moonlight_2026-04-07_18-03-51_hls/
  playlist.m3u8     # HLS manifest
  init.mp4          # fMP4 initialization segment (codec config)
  segment_0000.m4s  # 2-second media segments
  segment_0001.m4s
  ...
```

## Requirements

- `ffmpeg` (Homebrew: `brew install ffmpeg`)
- Moonlight recording with periodic IDR keyframes (the recorder requests IDR every 2 seconds via `LiRequestIdrFrame()`)

## Things That Don't Work

- **MPEG-TS segments with HEVC copy** — ffmpeg's HLS muxer produces TS segments with malformed AAC audio headers (0 channels, unspecified sample format) when combining `-c:v copy` of HEVC with AAC audio encode. Use fMP4 segments instead.
- **Single-pass MKV-to-HLS** — the negative audio start time from AAC priming samples causes audio dropout after the first segment in VLC and other players.
- **Apple `mediafilesegmenter`** — rejects MP4 files containing edit lists, which ffmpeg always produces from these MKVs. The two-pass ffmpeg approach works around this.
