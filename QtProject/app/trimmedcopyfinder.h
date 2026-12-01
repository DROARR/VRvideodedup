#ifndef TRIMMEDCOPYFINDER_H
#define TRIMMEDCOPYFINDER_H

#include <QHash>
#include <QString>
#include <QStringList>
#include <QVector>

#include <atomic>
#include <cstdint>
#include <optional>
#include <vector>

#include "audiofingerprint.h"
#include "visualtimeline.h"

class Prefs;
class Video;

struct TrimmedCopyMatch {
    int64_t offsetMs = 0;             // time in the first video = time in the second video + offsetMs
    int64_t overlapMs = 0;            // how much of their sound the two videos share
    int pictureSimilarity = 0;        // lowest pHash similarity (out of 64) among the frames that confirmed the pair
    bool byPicture = false;           // found by picture timelines because their sound did not line up
    bool offsetFromKeyframes = false; // settled from keyframes alone: offset within a keyframe spacing, not exact
    // Set when one of the two is a compilation and the other one of its sources (see CompilationFinder): which one,
    // how much of it comes from other videos, from how many.
    QString compilationFile;
    int compilationCoveragePercent = 0;
    int compilationSources = 0;
    bool compilationMayBeOriginal = false;
};

// For the scan log: each compilation found, its sources longest share first.
struct CompilationSummary {
    QString file;
    int coveragePercent = 0;
    QStringList sources;
    bool mayBeOriginal = false;
};

// Pairs of videos that are the same content at an offset: trimmed, cut, given another intro or remastered copies.
// Matching every pair of a library by sound is a global search (see AudioFingerprint::candidatePairs), unlike
// picture matching which compares each pair on its own. So the scan finds these pairs once, after all videos are
// processed, and the comparison window then looks pairs up here as one more way two videos can match.
class TrimmedCopyMatches
{
  public:
    void insert(const QString& first, const QString& second, TrimmedCopyMatch match);
    // The match with offsetMs expressed for the order asked, if this pair was found.
    std::optional<TrimmedCopyMatch> find(const QString& first, const QString& second) const;
    int size() const { return static_cast<int>(_matches.size()); }
    void addCompilation(CompilationSummary compilation) { _compilations.push_back(std::move(compilation)); }
    const std::vector<CompilationSummary>& compilations() const { return _compilations; }

  private:
    static QString key(const QString& first, const QString& second);
    QHash<QString, TrimmedCopyMatch> _matches; // offsets stored for the key's (sorted) order
    std::vector<CompilationSummary> _compilations;
};

namespace TrimmedCopyFinder
{
// Both pictures at aligned times must be this similar: frames of the same moment of two encodes differ by a few
// bits, while two videos sharing only their sound (two phones at one event, one background track) differ by many.
constexpr int MIN_PICTURE_SIMILARITY = 56;

struct Progress {
    std::atomic<int> done{0};
    std::atomic<int> total{0};
    std::atomic<int> settledByKeyframes{0};  // picture pairs matched from their keyframes alone (settledByKeyframes())
    std::atomic<int> rejectedByKeyframes{0}; // picture pairs dismissed from their keyframes alone (clearlyLookAlike())
    std::atomic<int> checkedFrameByFrame{0};
    std::atomic<int> compilations{0};
};

// Picture timeline alignments are confirmed frame by frame: at least two of three aligned keyframes of the shorter
// video must find a frame this similar in the longer one, all at one offset near the estimated one.
// Stricter than MIN_PICTURE_SIMILARITY: here the offset itself comes from looking-alike pictures.
constexpr int MIN_TIMELINE_CONFIRM_SIMILARITY = 58;
// Frames of the longer video within this of a candidate offset count as "at" that offset: a bit over one frame at
// 8 fps, so copies with other frame rates still line up.
constexpr int64_t OFFSET_MATCH_TOLERANCE_MS = 150;

// Videos must have been processed with the matching options enabled, so that sound peaks and picture timelines are
// loaded. Sound is tried first; pairs it did not match are then tried by picture when timelines are present.
TrimmedCopyMatches find(const QVector<Video*>& videos, const Prefs& prefs, Progress* progress = nullptr);
void addCompilations(const QVector<Video*>& videos, TrimmedCopyMatches& matches, Progress* progress);

// The picture check on its own: the lowest similarity of the agreeing frames when at least two compared frames
// agree (and at most one does not), none otherwise.
std::optional<int> confirmPictures(const Video& first, const Video& second,
                                   const AudioFingerprint::Alignment& alignment, const Prefs& prefs);

// A picture timeline alignment decisive on its own: many keyframes of the clip close to the longer video's at one
// offset, which alone covers enough of the clip, nearly all of them looking clearly more like their own moment than
// like any other. Why: confirming each alignment frame by frame decodes up to a few thousand frames of both videos,
// and a scan of ~11,000 VR videos had ~10,000 to confirm, days of work. That check exists for pictures that look
// alike without being one moment (one room filmed in two scenes by a fixed camera); those look about as much like
// many moments of the other video. In the fixtures, copies have 85-100% of their supporting keyframes distinctive
// and median 0-6 bits apart; two scenes of one set 0% and 9 bits. Anything less certain is checked frame by frame.
constexpr int MIN_DECISIVE_KEYFRAMES = 10;
constexpr int MAX_DECISIVE_MEDIAN_BITS_APART = 6;
constexpr int MIN_DECISIVE_DISTINCTIVE_PERCENT = 80;
std::optional<TrimmedCopyMatch> settledByKeyframes(const VisualTimeline::Alignment& alignment);

// A picture timeline alignment whose keyframes look about as much like many moments of the longer video as like
// their own: a place filmed again (a studio's set, a fixed camera's room), not a copy. Dismissed without the frame by
// frame check, which rejected these anyway after decoding thousands of frames, and which on a VR library they were
// most of. The cost: a copy of footage that barely changes (one long still shot) is not found by picture.
constexpr int MIN_KEYFRAMES_TO_DISMISS = 6;
constexpr int MAX_LOOK_ALIKE_DISTINCTIVE_PERCENT = 20;
bool clearlyLookAlike(const VisualTimeline::Alignment& alignment);

// How a sound pair's keyframe timelines read at its sound offset (see keyframesAtSoundOffset() in the .cpp).
enum class KeyframeVerdict {
    sameVideo, // decisive keyframes agree with the sound: a match without decoding
    lookAlike, // keyframes only look alike at that offset: dismissed without decoding
    undecided  // no timelines, or they line up elsewhere or not decisively: pictures are decoded
};
KeyframeVerdict keyframesAtSoundOffset(const Video& first, const Video& second, const AudioFingerprint::Alignment& sound);
int keyframeSimilarity(const Video& first, const Video& second);
// Keyframes are a second or more apart and their offset is an estimate; a sound offset this close is the same one.
constexpr int64_t MAX_SOUND_KEYFRAME_DISAGREEMENT_MS = 2000;

// The frame by frame check of a picture timeline alignment (first = longer video, second = the clip): the refined,
// frame exact match when it holds, none otherwise.
std::optional<TrimmedCopyMatch> confirmTimeline(const QString& first, const QString& second,
                                                const VisualTimeline::Alignment& alignment);
} // namespace TrimmedCopyFinder

#endif // TRIMMEDCOPYFINDER_H
