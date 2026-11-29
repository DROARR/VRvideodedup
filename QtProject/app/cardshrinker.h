#ifndef CARDSHRINKER_H
#define CARDSHRINKER_H

// Standard headers before ffmpeg.h: it includes FFmpeg's C headers inside a namespace, so the C library headers they
// pull in must already be included outside it.
#include <cerrno>
#include <cinttypes>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>

#include "ffmpeg.h"

// Shrinks pictures decoded on the graphics card on the card itself, so only a small picture is copied back.
//
// Why: a picture timeline needs each keyframe only as a 64 pixel picture, yet copying each decoded 8K keyframe (~45 MB)
// back to the processor took about a third of every video's time, and shrinking it there another eighth. The card's
// video processor shrinks it in place to about 1024 pixels (~1.5 MB) before the copy; the processor then shrinks that
// the rest of the way as before. Not straight to 64 pixels: the card's scaler is made for ordinary resizing and at
// 120:1 would skip most pixels. Through 1024 pixels, fingerprints stay within a bit or two of shrinking the full
// picture, so timelines cached before stay comparable.
//
// Windows (D3D11) only. Elsewhere, and whenever the card cannot do it (a format its video processor refuses, any
// failure), shrink() returns null and the whole picture is copied back instead, which always works.
class CardShrinker
{
  public:
    // Pictures at most this big on their longer side are copied back whole: shrinking first would save little.
    static constexpr int SHRINK_ABOVE_EDGE = 1536;
    static constexpr int SHRUNK_EDGE = 1024;

    CardShrinker();
    ~CardShrinker();
    CardShrinker(const CardShrinker&) = delete;
    CardShrinker& operator=(const CardShrinker&) = delete;

    // `frame` decoded on the card, shrunk to SHRUNK_EDGE on its longer side, in memory the scaler can read (NV12), or
    // null if not done. Valid until the next call. After a failure it stops trying for this decoder.
    const ffmpeg::AVFrame* shrink(const ffmpeg::AVFrame* frame);

    // Why Windows removed the card connection behind `hwDeviceContext` (an FFmpeg hardware device), e.g.
    // "887a0006 device hung"; empty when it was not removed, or not on Windows.
    static std::string removedReason(const ffmpeg::AVBufferRef* hwDeviceContext);

    // What the last failed shrink() on this thread failed at, for the log; empty after a success.
    static std::string lastFailure();
    // shrink() failed for this decoder and stopped trying.
    bool broken() const { return _broken; }

  private:
    struct State;
    std::unique_ptr<State> _state;
    bool _broken = false;
};

#endif // CARDSHRINKER_H
