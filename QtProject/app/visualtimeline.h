#ifndef VISUALTIMELINE_H
#define VISUALTIMELINE_H

#include <QString>

#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

// Picture timelines, to find clips cut from a longer video when their sound cannot tell: replaced music, a voice
// over, sound edited separately, or no sound at all.
//
// Why keyframes: finding a clip inside a longer video means trying every offset, which needs pictures from all along
// both videos. Decoding them at regular times costs a whole group of pictures per sample, far too slow for 8K VR.
// Keyframes decode on their own, so sampling only them reads the file once and decodes a small fraction of it.
// The price is that two copies rarely have keyframes at the same moments, so a sample is compared with the other
// video's keyframes nearby in time; this suits VR's mostly steady camera, where nearby moments look alike.
// Because nearby moments look alike, and so do two scenes filmed in one room, an alignment found this way is only a
// candidate: TrimmedCopyFinder confirms it by decoding every frame around a few aligned times, which both pins the
// offset to a frame and rejects pictures that only look alike.
namespace VisualTimeline
{
// Bump whenever extraction parameters change, so that timelines cached by another version are recomputed.
constexpr int CACHE_VERSION = 1;

struct Sample {
    uint32_t timeMs = 0; // from the start of the video stream
    uint64_t phash = 0;
};

// Where pictures are decoded. The graphics card is used when it has a free slot and can decode the video, otherwise
// the processor; processorOnly exists so tests can check both give the same timeline.
enum class Decoding {
    cardWhenFree,
    processorOnly
};

struct ExtractionResult {
    std::vector<Sample> samples; // sorted by time
    QString error;               // decoding problem; samples then hold what could be read before it
    bool decodedOnCard = false;  // pictures came off the graphics card (false when the processor redid the video)
    QString pictureFormat;       // e.g. "hevc Main 10 7680x3840", for the log: says why the card declined a video
    QString cardNote;            // when meant for the card but decoded on the processor: why, for the log
    QString cardTrouble;         // trouble on the card even when it decoded: its connection removed, shrinking off
    // Where the time went, for the verbose log: what to speed up next.
    struct Times {
        int64_t readingNs = 0;        // jumping to and reading keyframes from the drive
        int64_t decodingNs = 0;       // decoding them, on the card or the processor
        int64_t copyingNs = 0;        // copying pictures decoded on the card back to the processor
        int64_t fingerprintingNs = 0; // shrinking and fingerprinting them
    } times;
};
ExtractionResult extract(const QString& filePathName, Decoding decoding = Decoding::cardWhenFree);

// Every decodable frame between two times, as samples: used to confirm an alignment frame by frame.
std::vector<Sample> decodeRange(const QString& filePathName, int64_t fromMs, int64_t toMs,
                                Decoding decoding = Decoding::cardWhenFree);

struct Alignment {
    bool aligned = false;
    int64_t offsetMs = 0;    // time in a = time in b + offsetMs, estimated from keyframes (not frame exact)
    int64_t toleranceMs = 0; // how far the true offset may be from the estimate
    int64_t overlapMs = 0;   // time of b found in a
    std::vector<uint32_t> matchedSampleTimesMs; // b samples supporting the offset, to confirm against
    // How decisive the keyframes are on their own (see TrimmedCopyFinder::settledByKeyframes): of b's samples looking
    // like any of a's, how many support the offset; how far apart those are at the median; how many look clearly more
    // like their moment of a than like any other (a copy) rather than about as much like many (a set filmed again);
    // and how much of b the offset covers by itself.
    int samplesLookingAlike = 0;
    int medianBitsApart = 64;
    int distinctiveSamples = 0;
    int64_t offsetOverlapMs = 0;
    bool offsetAloneAligned = false;
};
Alignment align(const std::vector<Sample>& a, const std::vector<Sample>& b, int64_t aDurationMs, int64_t bDurationMs);

// Pairs (indexes into the input, first < second) sharing enough similar samples at one offset to be worth aligning.
std::vector<std::pair<int, int>> candidatePairs(const std::vector<const std::vector<Sample>*>& samplesPerVideo);

// Two samples of the same moment of two encodes differ by a few bits; this many bits apart they are counted as
// "looking alike", which nearby moments of a steady shot also do.
constexpr int CLOSE_BITS = 10;
} // namespace VisualTimeline

#endif // VISUALTIMELINE_H
