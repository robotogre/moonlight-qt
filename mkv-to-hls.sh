#!/bin/bash
set -euo pipefail

if [ $# -lt 1 ]; then
    echo "Usage: $0 <input.mkv> [output_dir]"
    exit 1
fi

INPUT="$1"
if [ ! -f "$INPUT" ]; then
    echo "Error: File not found: $INPUT"
    exit 1
fi

BASENAME="$(basename "${INPUT%.*}")"
OUTPUT_DIR="${2:-$(dirname "$INPUT")/${BASENAME}_hls}"

mkdir -p "$OUTPUT_DIR"

# Step 1: Remux to a clean fragmented MP4 (no edit lists, no negative timestamps)
TEMP_MP4="$OUTPUT_DIR/_temp_clean.mp4"
ffmpeg -y -i "$INPUT" \
    -c:v copy -tag:v hvc1 \
    -c:a aac -b:a 192k -ac 2 \
    -avoid_negative_ts make_zero \
    "$TEMP_MP4"

# Step 2: Segment the clean MP4 into HLS
ffmpeg -y -i "$TEMP_MP4" \
    -c copy \
    -f hls \
    -hls_time 2 \
    -hls_list_size 0 \
    -hls_segment_type fmp4 \
    -hls_fmp4_init_filename "init.mp4" \
    -hls_segment_filename "$OUTPUT_DIR/segment_%04d.m4s" \
    "$OUTPUT_DIR/playlist.m3u8"

rm -f "$TEMP_MP4"

echo ""
echo "Done: $OUTPUT_DIR/playlist.m3u8"
