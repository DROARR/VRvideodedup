#include "compilationfinder.h"

#include "scancontrol.h"

#include <QtConcurrent>

#include <algorithm>
#include <bit>
#include <climits>
#include <cstdlib>
#include <map>
#include <mutex>

namespace CompilationFinder
{
namespace
{
using VisualTimeline::Sample;

// As in VisualTimeline::align: one offset between two copies shows up spread over about a keyframe spacing.
constexpr int64_t MIN_WINDOW_MS = 2000;
constexpr int64_t MAX_WINDOW_MS = 8000;
constexpr int64_t MAX_SAMPLE_COVER_MS = 5000; // per side
// A keyframe looking this many bits closer to its moment of the other video than to any other is distinctive.
constexpr int MIN_DISTINCTIVE_MARGIN_BITS = 3;
// Keyframes of one stretch are at most this many spacings apart: further apart, they are two stretches that happen
// to share an offset (a compilation can hold two pieces of one video).
constexpr int64_t MAX_STRETCH_GAP_SPACINGS = 3;
constexpr int64_t MIN_STRETCH_GAP_MS = 12000;

int bitsApart(uint64_t a, uint64_t b)
{
    return std::popcount(a ^ b);
}

int64_t medianSpacingMs(const std::vector<Sample>& samples)
{
    if (samples.size() < 2)
        return 1000;
    std::vector<int64_t> spacings;
    for (size_t i = 1; i < samples.size(); ++i)
        spacings.push_back(static_cast<int64_t>(samples[i].timeMs) - samples[i - 1].timeMs);
    std::nth_element(spacings.begin(), spacings.begin() + static_cast<std::ptrdiff_t>(spacings.size() / 2),
                     spacings.end());
    return std::max<int64_t>(spacings[spacings.size() / 2], 1);
}

// Each keyframe of `whole` with its close looks in `other`, by offset, to find its closest look away from an offset.
struct Looks {
    std::vector<int64_t> offsets; // sorted
    std::vector<int> bits;        // in the same order
    std::vector<int> minBefore;   // closest look among the first i
    std::vector<int> minAfter;    // closest look from i on

    void finish()
    {
        std::vector<size_t> order(offsets.size());
        for (size_t i = 0; i < order.size(); ++i)
            order[i] = i;
        std::sort(order.begin(), order.end(), [&](size_t l, size_t r) { return offsets[l] < offsets[r]; });
        std::vector<int64_t> sortedOffsets;
        std::vector<int> sortedBits;
        for (const size_t i : order) {
            sortedOffsets.push_back(offsets[i]);
            sortedBits.push_back(bits[i]);
        }
        offsets = std::move(sortedOffsets);
        bits = std::move(sortedBits);
        minBefore.assign(offsets.size() + 1, 65);
        minAfter.assign(offsets.size() + 1, 65);
        for (size_t i = 0; i < offsets.size(); ++i)
            minBefore[i + 1] = std::min(minBefore[i], bits[i]);
        for (size_t i = offsets.size(); i > 0; --i)
            minAfter[i - 1] = std::min(minAfter[i], bits[i - 1]);
    }
    int closestOutside(int64_t from, int64_t to) const
    {
        const size_t before = static_cast<size_t>(std::lower_bound(offsets.begin(), offsets.end(), from) - offsets.begin());
        const size_t after = static_cast<size_t>(std::upper_bound(offsets.begin(), offsets.end(), to) - offsets.begin());
        return std::min(minBefore[before], minAfter[after]);
    }
};

int64_t unionMs(std::vector<std::pair<int64_t, int64_t>> intervals)
{
    std::sort(intervals.begin(), intervals.end());
    int64_t covered = 0;
    int64_t reach = INT64_MIN;
    for (const auto& [from, to] : intervals) {
        if (to <= from)
            continue;
        if (from > reach) {
            covered += to - from;
            reach = to;
        }
        else if (to > reach) {
            covered += to - reach;
            reach = to;
        }
    }
    return covered;
}
} // namespace

std::vector<SharedSegment> sharedSegments(const std::vector<Sample>& whole, const std::vector<Sample>& other)
{
    std::vector<SharedSegment> found;
    if (static_cast<int>(whole.size()) < MIN_SEGMENT_KEYFRAMES || static_cast<int>(other.size()) < MIN_SEGMENT_KEYFRAMES)
        return found;

    struct Match {
        int64_t offset; // whole time - other time
        uint32_t index; // into whole
        int bits;
    };
    std::vector<Match> matches;
    std::vector<Looks> looks(whole.size());
    for (uint32_t w = 0; w < whole.size(); ++w)
        for (const Sample& o : other) {
            const int bits = bitsApart(whole[w].phash, o.phash);
            if (bits <= VisualTimeline::CLOSE_BITS) {
                const int64_t offset = static_cast<int64_t>(whole[w].timeMs) - o.timeMs;
                matches.push_back({offset, w, bits});
                looks[w].offsets.push_back(offset);
                looks[w].bits.push_back(bits);
            }
        }
    if (matches.empty())
        return found;
    for (Looks& look : looks)
        look.finish();
    std::sort(matches.begin(), matches.end(), [](const Match& l, const Match& r) { return l.offset < r.offset; });

    const int64_t wholeSpacing = medianSpacingMs(whole);
    const int64_t spacing = (wholeSpacing + medianSpacingMs(other)) / 2;
    const int64_t window = std::clamp<int64_t>(spacing * 3 / 2, MIN_WINDOW_MS, MAX_WINDOW_MS);
    const int64_t maxGap = std::max(MAX_STRETCH_GAP_SPACINGS * wholeSpacing, MIN_STRETCH_GAP_MS);
    const int64_t cover = std::min(wholeSpacing / 2, MAX_SAMPLE_COVER_MS);

    // Windows of offsets, stepping half a window: every offset falls fully inside one of them.
    size_t end = 0;
    int64_t nextStart = INT64_MIN;
    for (size_t start = 0; start < matches.size(); ++start) {
        if (matches[start].offset < nextStart)
            continue;
        nextStart = matches[start].offset + window / 2;
        end = std::max(end, start);
        while (end < matches.size() && matches[end].offset - matches[start].offset <= window)
            ++end;
        std::map<uint32_t, const Match*> best; // closest look of each keyframe of whole in this window
        for (size_t m = start; m < end; ++m) {
            auto [entry, added] = best.try_emplace(matches[m].index, &matches[m]);
            if (!added && matches[m].bits < entry->second->bits)
                entry->second = &matches[m];
        }
        if (static_cast<int>(best.size()) < MIN_SEGMENT_KEYFRAMES)
            continue;
        const int64_t awayFrom = matches[start].offset - window;
        const int64_t awayTo = matches[end - 1].offset + window;

        std::vector<const Match*> stretch;
        auto closeStretch = [&]() {
            if (static_cast<int>(stretch.size()) >= MIN_SEGMENT_KEYFRAMES) {
                std::vector<int> bits;
                std::vector<int64_t> offsets;
                int distinctive = 0;
                for (const Match* match : stretch) {
                    bits.push_back(match->bits);
                    offsets.push_back(match->offset);
                    if (looks[match->index].closestOutside(awayFrom, awayTo) - match->bits
                        >= MIN_DISTINCTIVE_MARGIN_BITS)
                        ++distinctive;
                }
                std::nth_element(bits.begin(), bits.begin() + static_cast<std::ptrdiff_t>(bits.size() / 2), bits.end());
                std::nth_element(offsets.begin(), offsets.begin() + static_cast<std::ptrdiff_t>(offsets.size() / 2),
                                 offsets.end());
                SharedSegment segment;
                segment.fromMs = std::max<int64_t>(0, static_cast<int64_t>(whole[stretch.front()->index].timeMs) - cover);
                segment.toMs = static_cast<int64_t>(whole[stretch.back()->index].timeMs) + cover;
                segment.offsetMs = offsets[offsets.size() / 2];
                segment.medianBitsApart = bits[bits.size() / 2];
                if (segment.medianBitsApart <= MAX_SEGMENT_MEDIAN_BITS_APART
                    && distinctive * 100 >= static_cast<int>(stretch.size()) * MIN_SEGMENT_DISTINCTIVE_PERCENT
                    && segment.toMs - segment.fromMs >= MIN_SOURCE_MS)
                    found.push_back(segment);
            }
            stretch.clear();
        };
        for (const auto& [index, match] : best) { // by index, so in time order
            if (!stretch.empty()
                && static_cast<int64_t>(whole[index].timeMs) - whole[stretch.back()->index].timeMs > maxGap)
                closeStretch();
            stretch.push_back(match);
        }
        closeStretch();
    }

    // Overlapping windows find a stretch more than once: one stretch per overlapping range at about one offset.
    std::sort(found.begin(), found.end(),
              [](const SharedSegment& l, const SharedSegment& r) { return l.fromMs < r.fromMs; });
    std::vector<SharedSegment> merged;
    for (const SharedSegment& segment : found) {
        auto into = std::find_if(merged.begin(), merged.end(), [&](const SharedSegment& kept) {
            return segment.fromMs <= kept.toMs && kept.fromMs <= segment.toMs
                   && std::abs(segment.offsetMs - kept.offsetMs) <= window;
        });
        if (into == merged.end()) {
            merged.push_back(segment);
            continue;
        }
        if (segment.toMs - segment.fromMs > into->toMs - into->fromMs) {
            into->offsetMs = segment.offsetMs;
            into->medianBitsApart = segment.medianBitsApart;
        }
        into->fromMs = std::min(into->fromMs, segment.fromMs);
        into->toMs = std::max(into->toMs, segment.toMs);
    }
    return merged;
}

std::vector<Compilation> find(const std::vector<Timeline>& timelines, std::atomic<int>* done, std::atomic<int>* total)
{
    std::vector<const std::vector<Sample>*> samples;
    for (const Timeline& timeline : timelines)
        samples.push_back(timeline.samples);
    const std::vector<std::pair<int, int>> candidates = VisualTimeline::candidatePairs(samples);
    if (total != nullptr)
        *total += static_cast<int>(candidates.size());

    // Stretches of each video found in each other video: video -> other -> stretches.
    std::vector<std::map<int, std::vector<SharedSegment>>> found(timelines.size());
    std::mutex foundMutex;
    QtConcurrent::blockingMap(candidates, [&](const std::pair<int, int>& pair) {
        if (!ScanControl::stopRequested()) {
            const auto [first, second] = pair;
            std::vector<SharedSegment> inFirst = sharedSegments(*timelines[first].samples, *timelines[second].samples);
            std::vector<SharedSegment> inSecond = sharedSegments(*timelines[second].samples, *timelines[first].samples);
            const std::lock_guard lock(foundMutex);
            if (!inFirst.empty())
                found[first][second] = std::move(inFirst);
            if (!inSecond.empty())
                found[second][first] = std::move(inSecond);
        }
        if (done != nullptr)
            ++*done;
    });

    std::vector<Compilation> compilations;
    for (int video = 0; video < static_cast<int>(timelines.size()); ++video) {
        const int64_t duration = timelines[video].durationMs;
        if (duration < MIN_COMPILATION_MS || found[video].empty())
            continue;
        Compilation compilation;
        compilation.video = video;
        bool cutFromAnother = false;
        std::vector<std::pair<int64_t, int64_t>> covered;
        for (const auto& [other, segments] : found[video]) {
            std::vector<std::pair<int64_t, int64_t>> intervals;
            Source source;
            source.video = other;
            for (const SharedSegment& segment : segments) {
                intervals.push_back({segment.fromMs, std::min(segment.toMs, duration)});
                if (segment.toMs - segment.fromMs > source.longest.toMs - source.longest.fromMs)
                    source.longest = segment;
            }
            source.coveredMs = unionMs(intervals);
            if (source.coveredMs * 100 >= duration * COPY_COVERAGE_PERCENT) {
                // Most of it is in this one video: a copy of it, which is not a source, or the longer original it was
                // cut from, which makes it a cut copy rather than a compilation.
                if (timelines[other].durationMs * 100 > duration * (100 + (100 - COPY_COVERAGE_PERCENT)))
                    cutFromAnother = true;
                continue;
            }
            if (source.coveredMs < MIN_SOURCE_MS)
                continue;
            // How much of the source is in this video: a piece taken out of a longer video leaves the rest of it out.
            const auto back = found[other].find(video);
            if (back != found[other].end()) {
                std::vector<std::pair<int64_t, int64_t>> theirs;
                for (const SharedSegment& segment : back->second)
                    theirs.push_back({segment.fromMs, std::min(segment.toMs, timelines[other].durationMs)});
                source.isPieceOfLongerVideo =
                    unionMs(theirs) * 100 < timelines[other].durationMs * COPY_COVERAGE_PERCENT;
            }
            else {
                source.isPieceOfLongerVideo = true;
            }
            covered.insert(covered.end(), intervals.begin(), intervals.end());
            compilation.sources.push_back(source);
        }
        const auto pieces = std::count_if(compilation.sources.begin(), compilation.sources.end(),
                                          [](const Source& source) { return source.isPieceOfLongerVideo; });
        if (cutFromAnother || pieces < MIN_SOURCES)
            continue;
        compilation.coveredMs = std::min(unionMs(covered), duration);
        compilation.coveragePercent = static_cast<int>(compilation.coveredMs * 100 / duration);
        if (compilation.coveragePercent < MIN_COVERAGE_PERCENT)
            continue;
        std::sort(compilation.sources.begin(), compilation.sources.end(),
                  [](const Source& l, const Source& r) { return l.coveredMs > r.coveredMs; });
        compilations.push_back(std::move(compilation));
    }

    // An original whose parts went into several compilations is covered by them just like a compilation is by its
    // sources; what sets it apart is that its "sources" are themselves compilations drawing from it.
    std::map<int, const Compilation*> byVideo;
    for (const Compilation& compilation : compilations)
        byVideo[compilation.video] = &compilation;
    std::vector<bool> mayBeOriginal(compilations.size(), false);
    for (size_t i = 0; i < compilations.size(); ++i) {
        int drawingFromIt = 0;
        for (const Source& source : compilations[i].sources) {
            const auto other = byVideo.find(source.video);
            if (other != byVideo.end()
                && std::any_of(other->second->sources.begin(), other->second->sources.end(),
                               [&](const Source& theirs) { return theirs.video == compilations[i].video; }))
                ++drawingFromIt;
        }
        mayBeOriginal[i] = drawingFromIt * 2 > static_cast<int>(compilations[i].sources.size());
    }
    for (size_t i = 0; i < compilations.size(); ++i)
        compilations[i].mayBeOriginal = mayBeOriginal[i];
    return compilations;
}
} // namespace CompilationFinder
