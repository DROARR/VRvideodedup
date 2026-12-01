#include "trimmedcopyfinder.h"

#include <algorithm>
#include <cstdlib>

#include "compilationfinder.h"
#include "scancontrol.h"
#include "video.h"
#include "visualfingerprint.h"

#include <QtConcurrent>

#include <algorithm>
#include <bit>
#include <memory>

namespace
{
// Captures go through throwaway Video objects: capturing updates a few members of the Video (decoded sizes,
// guessed frame rates), and a video can be part of several pairs being confirmed in parallel.
std::unique_ptr<Video> captureCopy(const Video& video, const Prefs& prefs)
{
    auto copy = std::make_unique<Video>(prefs, video._filePathName);
    copy->duration = video.duration;
    copy->size = video.size;
    copy->framerate = video.framerate;
    copy->width = video.width;
    copy->height = video.height;
    return copy;
}

std::optional<uint64_t> framePhash(const QImage& frame)
{
    if (frame.isNull())
        return std::nullopt;
    const FrameAnalysis analysis = VisualFingerprintBuilder::analyzeFrame(frame);
    if (!analysis.informative)
        return std::nullopt; // a black or flat frame says nothing about whether the pictures are the same
    // Bars are judged per frame here: a remaster may add or remove letterboxing.
    const auto crop = VisualFingerprintBuilder::unanimousBlackBarCrop({analysis});
    const QImage tile = VisualFingerprintBuilder::transformTile(frame, crop, FingerprintRotation::none);
    return VisualFingerprintBuilder::build(tile, true).phash;
}
} // namespace

QString TrimmedCopyMatches::key(const QString& first, const QString& second)
{
    return first < second ? first + QChar('\n') + second : second + QChar('\n') + first;
}

void TrimmedCopyMatches::insert(const QString& first, const QString& second, TrimmedCopyMatch match)
{
    if (second < first)
        match.offsetMs = -match.offsetMs;
    _matches.insert(key(first, second), match);
}

std::optional<TrimmedCopyMatch> TrimmedCopyMatches::find(const QString& first, const QString& second) const
{
    const auto found = _matches.constFind(key(first, second));
    if (found == _matches.constEnd())
        return std::nullopt;
    TrimmedCopyMatch match = found.value();
    if (second < first)
        match.offsetMs = -match.offsetMs;
    return match;
}

namespace
{
std::optional<int> confirmWithCaptureCopies(Video& firstCapture, Video& secondCapture,
                                            const AudioFingerprint::Alignment& alignment)
{
    // Sample inside the strongest stretch of shared sound, middle first; edges only replace uninformative frames.
    constexpr double fractions[] = {0.5, 0.25, 0.75, 0.1, 0.9};
    const int64_t span = alignment.segmentEndMs - alignment.segmentStartMs;
    int compared = 0;
    int agreeing = 0;
    int lowest = 64;
    for (const double fraction : fractions) {
        if (compared == 3)
            break;
        const int64_t secondMs = alignment.segmentStartMs + static_cast<int64_t>(static_cast<double>(span) * fraction);
        const int64_t firstMs = secondMs + alignment.offsetMs;
        if (firstMs < 0 || firstMs >= firstCapture.duration || secondMs >= secondCapture.duration)
            continue;
        const auto firstHash = framePhash(firstCapture.ffmpegLib_captureAtMs(firstMs));
        if (!firstHash)
            continue;
        const auto secondHash = framePhash(secondCapture.ffmpegLib_captureAtMs(secondMs));
        if (!secondHash)
            continue;
        ++compared;
        const int similarity = 64 - std::popcount(*firstHash ^ *secondHash);
        if (similarity >= TrimmedCopyFinder::MIN_PICTURE_SIMILARITY) {
            ++agreeing;
            lowest = qMin(lowest, similarity);
        }
    }
    if (compared >= 2 && agreeing >= 2 && compared - agreeing <= 1)
        return lowest;
    return std::nullopt;
}
} // namespace

std::optional<int> TrimmedCopyFinder::confirmPictures(const Video& first, const Video& second,
                                                      const AudioFingerprint::Alignment& alignment, const Prefs& prefs)
{
    const auto firstCapture = captureCopy(first, prefs);
    const auto secondCapture = captureCopy(second, prefs);
    return confirmWithCaptureCopies(*firstCapture, *secondCapture, alignment);
}

std::optional<TrimmedCopyMatch> TrimmedCopyFinder::settledByKeyframes(const VisualTimeline::Alignment& alignment)
{
    const int supporting = static_cast<int>(alignment.matchedSampleTimesMs.size());
    if (!alignment.aligned || !alignment.offsetAloneAligned || supporting < MIN_DECISIVE_KEYFRAMES
        || alignment.medianBitsApart > MAX_DECISIVE_MEDIAN_BITS_APART
        || alignment.distinctiveSamples * 100 < supporting * MIN_DECISIVE_DISTINCTIVE_PERCENT)
        return std::nullopt;
    TrimmedCopyMatch match;
    match.offsetMs = alignment.offsetMs; // from keyframes: within a keyframe spacing, not frame exact
    match.overlapMs = alignment.offsetOverlapMs;
    match.pictureSimilarity = 64 - alignment.medianBitsApart;
    match.byPicture = true;
    match.offsetFromKeyframes = true;
    return match;
}

bool TrimmedCopyFinder::clearlyLookAlike(const VisualTimeline::Alignment& alignment)
{
    const int supporting = static_cast<int>(alignment.matchedSampleTimesMs.size());
    return supporting >= MIN_KEYFRAMES_TO_DISMISS
           && alignment.distinctiveSamples * 100 < supporting * MAX_LOOK_ALIKE_DISTINCTIVE_PERCENT;
}

std::optional<TrimmedCopyMatch> TrimmedCopyFinder::confirmTimeline(const QString& first, const QString& second,
                                                                   const VisualTimeline::Alignment& alignment)
{
    const std::vector<uint32_t>& times = alignment.matchedSampleTimesMs;
    if (times.empty())
        return std::nullopt;
    // Three keyframes spread over the supporting ones; the clip's own keyframe is decoded exactly, and every frame of
    // the longer video within the estimate's tolerance is compared with it.
    std::vector<size_t> picks = {times.size() / 4, times.size() / 2, times.size() * 3 / 4};
    picks.erase(std::unique(picks.begin(), picks.end()), picks.end());

    // For each picked moment, how alike every nearby frame of the longer video is, by its offset from the moment.
    struct Nearby {
        int64_t offsetMs;
        int similarity;
    };
    std::vector<std::vector<Nearby>> moments;
    for (const size_t pick : picks) {
        const int64_t clipMs = times[pick];
        const std::vector<VisualTimeline::Sample> clipFrames = VisualTimeline::decodeRange(second, clipMs, clipMs);
        if (clipFrames.empty())
            continue;
        const int64_t centre = clipMs + alignment.offsetMs;
        const std::vector<VisualTimeline::Sample> frames =
            VisualTimeline::decodeRange(first, centre - alignment.toleranceMs, centre + alignment.toleranceMs);
        if (frames.empty())
            continue;
        std::vector<Nearby> nearby;
        for (const VisualTimeline::Sample& frame : frames)
            nearby.push_back({static_cast<int64_t>(frame.timeMs) - clipMs,
                              64 - std::popcount(frame.phash ^ clipFrames.front().phash)});
        moments.push_back(std::move(nearby));
    }
    const int compared = static_cast<int>(moments.size());
    if (compared < 2)
        return std::nullopt;

    // One offset must explain every moment at once. Judging each moment's best frame on its own picks scattered
    // offsets on steady footage, where many neighbouring frames are about as alike; trying every candidate offset
    // against all moments together finds the one the clip was cut at, and pictures that merely look alike (one
    // room, two scenes) still fail because no single offset fits them all.
    auto similarityAt = [](const std::vector<Nearby>& nearby, int64_t offset) {
        int best = 0;
        for (const Nearby& frame : nearby)
            if (qAbs(frame.offsetMs - offset) <= OFFSET_MATCH_TOLERANCE_MS)
                best = qMax(best, frame.similarity);
        return best;
    };
    int bestAgreeing = 0;
    int bestTotal = 0;
    int64_t bestOffset = 0;
    int bestLowest = 0;
    for (const std::vector<Nearby>& source : moments)
        for (const Nearby& candidate : source) {
            int agreeing = 0;
            int total = 0;
            int lowest = 64;
            for (const std::vector<Nearby>& nearby : moments) {
                const int similarity = similarityAt(nearby, candidate.offsetMs);
                total += similarity;
                if (similarity >= MIN_TIMELINE_CONFIRM_SIMILARITY) {
                    ++agreeing;
                    lowest = qMin(lowest, similarity);
                }
            }
            if (agreeing > bestAgreeing || (agreeing == bestAgreeing && total > bestTotal)) {
                bestAgreeing = agreeing;
                bestTotal = total;
                bestOffset = candidate.offsetMs;
                bestLowest = lowest;
            }
        }
    if (bestAgreeing < 2 || compared - bestAgreeing > 1)
        return std::nullopt;
    TrimmedCopyMatch match;
    match.offsetMs = bestOffset;
    match.overlapMs = alignment.overlapMs;
    match.pictureSimilarity = bestLowest;
    match.byPicture = true;
    return match;
}

// The keyframe timelines of a pair that sound lined up, read at that offset. Confirming each sound pair by decoding
// pictures at a few aligned times costs seconds of reading 8K video from a drive per pair, which made sound scans of
// a large library take days once tens of thousands of pairs lined up. When both videos have keyframe timelines
// (cached by an earlier picture scan) and they line up at the same offset, the same rules that settle picture pairs
// decide (settledByKeyframes(), clearlyLookAlike()); otherwise, or when the keyframes line up elsewhere or not at
// all (rotated copies, too few keyframes), the pictures are decoded as before.
TrimmedCopyFinder::KeyframeVerdict TrimmedCopyFinder::keyframesAtSoundOffset(
    const Video& first, const Video& second, const AudioFingerprint::Alignment& sound)
{
    if (first.visualTimeline.size() < 3 || second.visualTimeline.size() < 3)
        return KeyframeVerdict::undecided;
    const bool firstIsLonger = first.duration >= second.duration;
    const Video& longer = firstIsLonger ? first : second;
    const Video& shorter = firstIsLonger ? second : first;
    const VisualTimeline::Alignment pictures =
        VisualTimeline::align(longer.visualTimeline, shorter.visualTimeline, longer.duration, shorter.duration);
    if (!pictures.aligned)
        return KeyframeVerdict::undecided;
    // As the sound offset: time in first = time in second + offset.
    const int64_t picturesOffset = firstIsLonger ? pictures.offsetMs : -pictures.offsetMs;
    const int64_t tolerance = std::max<int64_t>(pictures.toleranceMs, MAX_SOUND_KEYFRAME_DISAGREEMENT_MS);
    if (std::abs(picturesOffset - sound.offsetMs) > tolerance)
        return KeyframeVerdict::undecided;
    if (settledByKeyframes(pictures))
        return KeyframeVerdict::sameVideo;
    if (clearlyLookAlike(pictures))
        return KeyframeVerdict::lookAlike;
    return KeyframeVerdict::undecided;
}

int TrimmedCopyFinder::keyframeSimilarity(const Video& first, const Video& second)
{
    const bool firstIsLonger = first.duration >= second.duration;
    const Video& longer = firstIsLonger ? first : second;
    const Video& shorter = firstIsLonger ? second : first;
    const VisualTimeline::Alignment pictures =
        VisualTimeline::align(longer.visualTimeline, shorter.visualTimeline, longer.duration, shorter.duration);
    return 64 - pictures.medianBitsApart;
}

TrimmedCopyMatches TrimmedCopyFinder::find(const QVector<Video*>& videos, const Prefs& prefs, Progress* progress)
{
    QVector<int> withSound;
    for (int index = 0; index < videos.size(); ++index)
        if (videos[index]->audioPeaksAvailable && videos[index]->duration >= AudioFingerprint::MIN_DURATION_MS)
            withSound.append(index);

    std::vector<const std::vector<AudioFingerprint::Peak>*> peaks;
    for (const int index : withSound)
        peaks.push_back(&videos[index]->audioPeaks);

    struct Candidate {
        int first = 0; // indexes into withSound
        int second = 0;
        AudioFingerprint::Alignment alignment;
        std::unique_ptr<Video> firstCapture;
        std::unique_ptr<Video> secondCapture;
        std::optional<TrimmedCopyMatch> match;
        bool decided = false; // by keyframes, so no pictures need decoding
    };
    std::vector<Candidate> candidates;
    for (const auto& [first, second] : AudioFingerprint::candidatePairs(peaks))
        candidates.push_back({first, second, {}, nullptr, nullptr, std::nullopt, false});
    if (progress != nullptr)
        progress->total = static_cast<int>(candidates.size());

    // 1. Align every candidate by sound: pure computation, in parallel. Landmarks are rebuilt per candidate rather
    //    than kept for every video: candidates are few and building them takes milliseconds, while keeping them all
    //    would cost gigabytes on large libraries.
    QtConcurrent::blockingMap(candidates, [&](Candidate& candidate) {
        if (ScanControl::stopRequested())
            return; // cancelled: the pair stays unaligned, so it is neither confirmed nor reported
        const Video& first = *videos[withSound[candidate.first]];
        const Video& second = *videos[withSound[candidate.second]];
        candidate.alignment =
            AudioFingerprint::align(AudioFingerprint::landmarks(first.audioPeaks),
                                    AudioFingerprint::landmarks(second.audioPeaks), first.duration, second.duration);
        if (!candidate.alignment.aligned) {
            if (progress != nullptr)
                ++progress->done;
            return;
        }
        // Keyframes settle most pairs without decoding: see keyframesAtSoundOffset().
        switch (keyframesAtSoundOffset(first, second, candidate.alignment)) {
        case KeyframeVerdict::sameVideo:
            candidate.match = TrimmedCopyMatch{candidate.alignment.offsetMs, candidate.alignment.overlapMs,
                                               keyframeSimilarity(first, second)};
            candidate.decided = true;
            if (progress != nullptr) {
                ++progress->settledByKeyframes;
                ++progress->done;
            }
            break;
        case KeyframeVerdict::lookAlike:
            candidate.decided = true;
            if (progress != nullptr) {
                ++progress->rejectedByKeyframes;
                ++progress->done;
            }
            break;
        case KeyframeVerdict::undecided:
            if (progress != nullptr && first.visualTimeline.size() >= 3 && second.visualTimeline.size() >= 3)
                ++progress->checkedFrameByFrame;
            break;
        }
    });

    // 2. Prepare capture copies on this one thread: constructing a Video writes state shared by all videos.
    for (Candidate& candidate : candidates)
        if (candidate.alignment.aligned && !candidate.decided) {
            candidate.firstCapture = captureCopy(*videos[withSound[candidate.first]], prefs);
            candidate.secondCapture = captureCopy(*videos[withSound[candidate.second]], prefs);
        }

    // 3. Confirm by picture, in parallel: each candidate decodes through its own copies, which are destroyed on this
    //    thread with the candidates, like they were created.
    QtConcurrent::blockingMap(candidates, [&](Candidate& candidate) {
        if (!candidate.alignment.aligned || candidate.decided || ScanControl::stopRequested())
            return;
        const std::optional<int> similarity =
            confirmWithCaptureCopies(*candidate.firstCapture, *candidate.secondCapture, candidate.alignment);
        if (similarity)
            candidate.match =
                TrimmedCopyMatch{candidate.alignment.offsetMs, candidate.alignment.overlapMs, *similarity};
        if (progress != nullptr)
            ++progress->done;
    });

    TrimmedCopyMatches matches;
    for (const Candidate& candidate : candidates)
        if (candidate.match)
            matches.insert(videos[withSound[candidate.first]]->_filePathName,
                           videos[withSound[candidate.second]]->_filePathName, *candidate.match);

    // Picture pass, for pairs sound could not match. The longer video of each pair is "first", so that alignment
    // measures how much of the clip is found in it.
    QVector<int> withTimeline;
    for (int index = 0; index < videos.size(); ++index)
        if (videos[index]->visualTimeline.size() >= 3 && !videos[index]->visualTimelineOnlyForSound
            && videos[index]->duration >= AudioFingerprint::MIN_DURATION_MS)
            withTimeline.append(index);
    std::vector<const std::vector<VisualTimeline::Sample>*> timelines;
    for (const int index : withTimeline)
        timelines.push_back(&videos[index]->visualTimeline);

    struct PictureCandidate {
        int longer = 0; // indexes into videos
        int shorter = 0;
        std::optional<TrimmedCopyMatch> match;
    };
    std::vector<PictureCandidate> pictureCandidates;
    for (const auto& [first, second] : VisualTimeline::candidatePairs(timelines)) {
        int longer = withTimeline[first];
        int shorter = withTimeline[second];
        if (videos[longer]->duration < videos[shorter]->duration)
            std::swap(longer, shorter);
        if (!matches.find(videos[longer]->_filePathName, videos[shorter]->_filePathName))
            pictureCandidates.push_back({longer, shorter, std::nullopt});
    }
    if (progress != nullptr)
        progress->total += static_cast<int>(pictureCandidates.size());

    // Decoding only uses each candidate's own FFmpeg contexts, so candidates are confirmed in parallel.
    QtConcurrent::blockingMap(pictureCandidates, [&](PictureCandidate& candidate) {
        if (ScanControl::stopRequested())
            return;
        const Video& longer = *videos[candidate.longer];
        const Video& shorter = *videos[candidate.shorter];
        const VisualTimeline::Alignment alignment =
            VisualTimeline::align(longer.visualTimeline, shorter.visualTimeline, longer.duration, shorter.duration);
        if (alignment.aligned) {
            candidate.match = settledByKeyframes(alignment);
            if (candidate.match) {
                if (progress != nullptr)
                    ++progress->settledByKeyframes;
            }
            else if (clearlyLookAlike(alignment)) {
                if (progress != nullptr)
                    ++progress->rejectedByKeyframes;
            }
            else {
                if (progress != nullptr)
                    ++progress->checkedFrameByFrame;
                candidate.match = confirmTimeline(longer._filePathName, shorter._filePathName, alignment);
                // A confirmation cut short by Stop decoded too few frames to be trusted.
                if (ScanControl::stopRequested())
                    candidate.match.reset();
            }
        }
        if (progress != nullptr)
            ++progress->done;
    });
    for (const PictureCandidate& candidate : pictureCandidates)
        if (candidate.match)
            matches.insert(videos[candidate.longer]->_filePathName, videos[candidate.shorter]->_filePathName,
                           *candidate.match);
    if (!ScanControl::stopRequested())
        addCompilations(videos, matches, progress);
    return matches;
}

// Compilations by keyframes, on every timeline loaded: those of the picture search, or those cached by an earlier one
// when only sound is searched (see CompilationFinder for why the pair searches above miss them). Each compilation is
// paired with each of its sources, so the comparison window shows them, labelled as such.
void TrimmedCopyFinder::addCompilations(const QVector<Video*>& videos, TrimmedCopyMatches& matches, Progress* progress)
{
    std::vector<CompilationFinder::Timeline> timelines;
    std::vector<int> videoOf;
    for (int index = 0; index < videos.size(); ++index)
        if (videos[index]->visualTimeline.size() >= static_cast<size_t>(CompilationFinder::MIN_SEGMENT_KEYFRAMES)) {
            timelines.push_back({videos[index]->_filePathName, videos[index]->duration, &videos[index]->visualTimeline});
            videoOf.push_back(index);
        }
    if (timelines.size() < 3)
        return;
    const std::vector<CompilationFinder::Compilation> compilations =
        CompilationFinder::find(timelines, progress ? &progress->done : nullptr, progress ? &progress->total : nullptr);
    for (const CompilationFinder::Compilation& compilation : compilations) {
        const Video& whole = *videos[videoOf[compilation.video]];
        CompilationSummary summary;
        summary.file = whole._filePathName;
        summary.coveragePercent = compilation.coveragePercent;
        summary.mayBeOriginal = compilation.mayBeOriginal;
        for (const CompilationFinder::Source& source : compilation.sources) {
            const Video& from = *videos[videoOf[source.video]];
            summary.sources.append(from._filePathName);
            // A pair already found keeps its own offset and evidence; it only learns it is part of a compilation.
            TrimmedCopyMatch match = matches.find(whole._filePathName, from._filePathName)
                                         .value_or(TrimmedCopyMatch{source.longest.offsetMs, source.coveredMs,
                                                                    64 - source.longest.medianBitsApart, true, true});
            match.compilationFile = whole._filePathName;
            match.compilationCoveragePercent = compilation.coveragePercent;
            match.compilationSources = static_cast<int>(compilation.sources.size());
            match.compilationMayBeOriginal = compilation.mayBeOriginal;
            matches.insert(whole._filePathName, from._filePathName, match);
        }
        matches.addCompilation(std::move(summary));
    }
    if (progress != nullptr)
        progress->compilations = static_cast<int>(compilations.size());
}
