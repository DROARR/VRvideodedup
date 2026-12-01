#ifndef COMPILATIONFINDER_H
#define COMPILATIONFINDER_H

#include <QString>

#include <atomic>
#include <cstdint>
#include <vector>

#include "visualtimeline.h"

// Compilations: videos stitched together from pieces of several other videos ("best of" and highlight reels).
//
// Why a search of its own: the cut copy search pairs two videos when most of the shorter one is found in the longer
// one. A 30-minute compilation holding 5 minutes of each of six videos fails that against every one of them, so none
// of its pairs were found. Here every video gets the stretches of it found in each other video, decisively, and a
// video mostly made of stretches found in at least two others is reported, with them.
//
// It works on keyframe timelines alone, so it needs no reading of the drives once timelines are cached.
namespace CompilationFinder
{
// A stretch of one video found in another, at one offset.
struct SharedSegment {
    int64_t fromMs = 0; // in the video searched
    int64_t toMs = 0;
    int64_t offsetMs = 0;    // time in the video searched = time in the other video + offsetMs (keyframe estimate)
    int medianBitsApart = 0; // of its keyframes against the other video's
};
// The stretches of `whole` found in `other`, each at one offset, kept only when decisive by the same rules that settle
// cut copies from keyframes (see TrimmedCopyFinder::settledByKeyframes): enough keyframes, nearly identical at the
// median, and most of them looking clearly more like their moment of `other` than like any other moment of it, so
// that two scenes filmed in one room are not taken for one.
std::vector<SharedSegment> sharedSegments(const std::vector<VisualTimeline::Sample>& whole,
                                          const std::vector<VisualTimeline::Sample>& other);

struct Timeline {
    QString file;
    int64_t durationMs = 0;
    const std::vector<VisualTimeline::Sample>* samples = nullptr;
};

struct Source {
    int video = 0;        // index into the timelines searched
    int64_t coveredMs = 0; // of the compilation found in this source, over all its stretches
    SharedSegment longest; // its longest stretch, to show
    // Most of the source is not in the compilation: it was taken out of a longer video. A source wholly inside it
    // could as well be a clip cut from it, so a video is only a compilation with MIN_SOURCES of these.
    bool isPieceOfLongerVideo = false;
};

struct Compilation {
    int video = 0; // index into the timelines searched
    int64_t coveredMs = 0;
    int coveragePercent = 0;
    std::vector<Source> sources; // longest share first
    // Most of its sources are reported as compilations too, with it among their sources: either it is a
    // compilation of compilations, or it is an original whose parts went into several compilations. Keyframes
    // cannot tell which, so the person is told to look.
    bool mayBeOriginal = false;
};

// Candidate pairs are added to `total` when known and counted in `done` as they are searched.
std::vector<Compilation> find(const std::vector<Timeline>& timelines, std::atomic<int>* done = nullptr,
                              std::atomic<int>* total = nullptr);

// A compilation lasts at least this long: shorter videos holding two clips are better seen as cut copies.
constexpr int64_t MIN_COMPILATION_MS = 60000;
// It must hold pieces of at least this many longer videos (a video holding only whole clips of others is, from the
// pictures alone, as much their original as their compilation: those pairs are found as cut copies instead)...
constexpr int MIN_SOURCES = 2;
// ...together covering at least this much of it...
constexpr int MIN_COVERAGE_PERCENT = 60;
// ...each giving at least this much (also the shortest stretch counted).
constexpr int64_t MIN_SOURCE_MS = 15000;
// A video covering this much of another by itself is a copy of it, or the original it was cut from.
constexpr int COPY_COVERAGE_PERCENT = 80;
// A stretch needs this many keyframes, nearly identical at the median, and mostly distinctive.
constexpr int MIN_SEGMENT_KEYFRAMES = 4;
constexpr int MAX_SEGMENT_MEDIAN_BITS_APART = 6;
constexpr int MIN_SEGMENT_DISTINCTIVE_PERCENT = 80;
} // namespace CompilationFinder

#endif // COMPILATIONFINDER_H
