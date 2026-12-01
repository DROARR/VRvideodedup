#!/usr/bin/env bash

# Regenerates the fixtures for finding compilations: videos stitched together from stretches of several others.
#
# Three sources are slow zooms into three regions of the Mandelbrot set (each moment distinct, like the picture cut
# fixtures). The compilation joins 25 s of each, re-encoded smaller with other keyframe spacings, as compilations are.
# Each source shares only a third of the compilation, which the cut copy search does not pair: the case this covers.

set -euo pipefail

fixture_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ffmpeg_bin="${FFMPEG_BIN:-ffmpeg}"
temporary_dir="$(mktemp -d)"
trap 'rm -r "$temporary_dir"' EXIT

run_ffmpeg() {
    "$ffmpeg_bin" -hide_banner -loglevel error -y "$@"
}

encode() {
    local keyframe_spacing="$1"
    shift
    echo -c:v libx264 -preset veryslow -crf 40 -pix_fmt yuv420p -g "$keyframe_spacing" -an -movflags +faststart "$@"
}

# Regions far apart, so that no source looks like another.
regions=("-0.743643:0.131825" "-0.1011:0.9563" "0.285:0.01")
for i in 0 1 2; do
    x="${regions[$i]%%:*}"
    y="${regions[$i]##*:}"
    run_ffmpeg -f lavfi -t 45 \
        -i "mandelbrot=size=128x72:rate=8:start_x=${x}:start_y=${y}:start_scale=2:end_scale=0.02:end_pts=360" \
        -c:v ffv1 "$temporary_dir/source$i.mkv"
    run_ffmpeg -i "$temporary_dir/source$i.mkv" $(encode 8) "$fixture_dir/c-source-$((i + 1)).mp4"
done

# 25 s of each source, from different places in each.
run_ffmpeg -ss 5 -to 30 -i "$temporary_dir/source0.mkv" -c copy "$temporary_dir/piece0.mkv"
run_ffmpeg -ss 15 -to 40 -i "$temporary_dir/source1.mkv" -c copy "$temporary_dir/piece1.mkv"
run_ffmpeg -ss 2 -to 27 -i "$temporary_dir/source2.mkv" -c copy "$temporary_dir/piece2.mkv"
run_ffmpeg -i "$temporary_dir/piece0.mkv" -i "$temporary_dir/piece1.mkv" -i "$temporary_dir/piece2.mkv" \
    -filter_complex "[0:v][1:v][2:v]concat=n=3:v=1:a=0,scale=112:64[v]" -map "[v]" $(encode 12) \
    "$fixture_dir/c-compilation.mp4"
