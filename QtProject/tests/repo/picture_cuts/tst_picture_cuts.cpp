#include <QDir>
#include <QFileInfo>
#include <QTemporaryDir>
#include <QtTest>

#include "../../../app/db.h"
#include "../../../app/hardwaredecoding.h"
#include "../../../app/prefs.h"
#include "../../../app/scancontrol.h"
#include "../../../app/trimmedcopyfinder.h"
#include "../../../app/video.h"
#include "../../../app/visualtimeline.h"

#include <bit>
#include <memory>
#include <random>

// End to end checks for finding clips cut from a longer video by picture, when their sound differs, on the
// fixtures made by samples/videos/picture-cuts/generate-fixtures.sh.
namespace
{
const QStringList pictureFixtures = {
    QStringLiteral("p-full.mp4"),
    QStringLiteral("p-cut-reencoded.mp4"),
    QStringLiteral("p-cut-lossless.mp4"),
    QStringLiteral("p-cut-remaster.mp4"),
    QStringLiteral("p-two-parts.mp4"),
    QStringLiteral("n-other-region.mp4"),
    QStringLiteral("n-same-set-other-action.mp4"),
    QStringLiteral("n-same-set-another-action.mp4"),
};
constexpr qint64 FIXTURE_BYTES_BUDGET = 900000;
// Steady footage looks alike for a while around each moment, so a picture alignment is only frame exact to within
// about the time the picture takes to change visibly.
constexpr int64_t OFFSET_TOLERANCE_MS = 1500;
constexpr int64_t KEYFRAME_OFFSET_TOLERANCE_MS = 3000;

QString samplesRoot()
{
    QDir candidate(QDir::currentPath());
    while (!candidate.exists(QStringLiteral("samples/videos/picture-cuts/generate-fixtures.sh")))
        if (!candidate.cdUp())
            return {};
    return candidate.absoluteFilePath(QStringLiteral("samples/videos"));
}
} // namespace

class TestPictureCuts : public QObject
{
    Q_OBJECT

  private slots:
    void initTestCase();
    void cleanup();
    void test_fixturesAndSizeBudget();
    void test_settingDefaultsOffAndPersists();
    void test_timelineIsNotReadWhenDisabled();
    void test_timelineSamplesKeyframes();
    void test_graphicsCardGivesTheProcessorsTimeline();
    void test_heavierVideosTakeMoreOfTheCard();
    void test_picturesManyVideosShareAreNoEvidence();
    void test_onlyDecisiveKeyframesSkipTheFrameByFrameCheck();
    void test_cutsWithOtherSoundAreFound();
    void test_lookAlikeRoomIsRejectedFrameByFrame();
    void test_soundFixturesGainNoWrongPairs();
    void test_timelineIsCachedAndReused();
    void test_stopInterruptsReadingAndSearch();

  private:
    std::shared_ptr<Video> processed(const QString& path, Prefs::USE_CACHE_OPTION cacheMode = Prefs::NO_CACHE,
                                     const QString& cachePath = QString(), bool byPicture = true,
                                     bool bySound = false) const;
    QString _root;
};

void TestPictureCuts::initTestCase()
{
    qSetMessagePattern(QStringLiteral("%{file}(%{line}) %{function}: %{message}"));
    _root = samplesRoot();
    QVERIFY2(!_root.isEmpty(), "Could not find samples/videos/picture-cuts");
}

void TestPictureCuts::cleanup()
{
    Prefs().resetSettings();
}

std::shared_ptr<Video> TestPictureCuts::processed(const QString& path, Prefs::USE_CACHE_OPTION cacheMode,
                                                  const QString& cachePath, bool byPicture, bool bySound) const
{
    Prefs prefs;
    prefs.resetSettings();
    prefs.thumbnailsMode(cutEnds);
    prefs.useCacheOption(cacheMode);
    if (cacheMode != Prefs::NO_CACHE) {
        prefs.cacheFilePathName(cachePath);
        Db::initDbAndCacheLocation(prefs);
    }
    prefs.detectCutCopiesByPicture(byPicture);
    prefs.detectTrimmedCopies(bySound);
    auto video = std::make_shared<Video>(prefs, path);
    const Video::ProcessingResult result = video->process();
    if (!result.success)
        qWarning() << path << "failed:" << result.errorMsg;
    return result.success ? video : nullptr;
}

void TestPictureCuts::test_fixturesAndSizeBudget()
{
    qint64 total = 0;
    for (const QString& file : pictureFixtures) {
        const QFileInfo info(QDir(_root).filePath(QStringLiteral("picture-cuts/") + file));
        QVERIFY2(info.isFile(), qPrintable(QStringLiteral("Missing fixture %1").arg(info.filePath())));
        total += info.size();
    }
    QVERIFY2(
        total <= FIXTURE_BYTES_BUDGET,
        qPrintable(
            QStringLiteral("Picture cut fixtures use %1 bytes; budget is %2").arg(total).arg(FIXTURE_BYTES_BUDGET)));
}

void TestPictureCuts::test_settingDefaultsOffAndPersists()
{
    Prefs prefs;
    prefs.resetSettings();
    QVERIFY(!prefs.detectCutCopiesByPicture());
    prefs.detectCutCopiesByPicture(true);
    QVERIFY(Prefs().detectCutCopiesByPicture());
    QVERIFY(QSettings(APP_NAME, APP_NAME).value(QStringLiteral("detect_cut_copies_by_picture")).toBool());
}

// Decoding keyframes of every video is the slowest part of a scan with this on, so it must only happen when asked.
void TestPictureCuts::test_timelineIsNotReadWhenDisabled()
{
    const auto video =
        processed(QDir(_root).filePath(QStringLiteral("picture-cuts/p-full.mp4")), Prefs::NO_CACHE, QString(), false);
    QVERIFY(video);
    QVERIFY(video->visualTimeline.empty());
}

void TestPictureCuts::test_timelineSamplesKeyframes()
{
    const VisualTimeline::ExtractionResult timeline =
        VisualTimeline::extract(QDir(_root).filePath(QStringLiteral("picture-cuts/p-full.mp4")));
    QVERIFY2(timeline.error.isEmpty(), qPrintable(timeline.error));
    // p-full.mp4 is 60 s with a keyframe every 5 s: one sample per keyframe, in time order.
    QCOMPARE(timeline.samples.size(), size_t(12));
    for (size_t i = 1; i < timeline.samples.size(); ++i)
        QVERIFY(timeline.samples[i].timeMs > timeline.samples[i - 1].timeMs);
}

// Decoding on the graphics card is only a speed-up: it must give the processor's timeline, keyframe for keyframe,
// and the same frames when confirming, for small pictures (p-full.mp4) and large ones (large-frames.mp4, 2560x1440).
// Machines without a usable card (CI) skip this; it runs on real scan PCs.
void TestPictureCuts::test_graphicsCardGivesTheProcessorsTimeline()
{
    // The card hands pictures back in another pixel layout (NV12), so fingerprints may differ by a bit or two; a
    // different picture would differ by far more than CLOSE_BITS.
    constexpr int MAX_BITS_APART = 4;
    for (const QString& file : {QStringLiteral("large-frames.mp4"), QStringLiteral("p-full.mp4")}) {
        const QString path = QDir(_root).filePath(QStringLiteral("picture-cuts/") + file);
        const VisualTimeline::ExtractionResult card = VisualTimeline::extract(path);
        if (!card.decodedOnCard)
            QSKIP("no graphics card decoder on this machine");
        const VisualTimeline::ExtractionResult processor =
            VisualTimeline::extract(path, VisualTimeline::Decoding::processorOnly);
        QVERIFY2(card.error.isEmpty(), qPrintable(card.error));
        QVERIFY(!processor.decodedOnCard);
        QVERIFY2(processor.samples.size() >= 3, qPrintable(file));
        QCOMPARE(card.samples.size(), processor.samples.size());
        for (size_t i = 0; i < card.samples.size(); ++i) {
            QCOMPARE(card.samples[i].timeMs, processor.samples[i].timeMs);
            QVERIFY2(std::popcount(card.samples[i].phash ^ processor.samples[i].phash) <= MAX_BITS_APART,
                     qPrintable(QStringLiteral("%1: keyframe at %2 ms looks different (%3 bits apart)")
                                    .arg(file)
                                    .arg(card.samples[i].timeMs)
                                    .arg(std::popcount(card.samples[i].phash ^ processor.samples[i].phash))));
        }

        const std::vector<VisualTimeline::Sample> cardFrames = VisualTimeline::decodeRange(path, 4000, 5000);
        const std::vector<VisualTimeline::Sample> processorFrames =
            VisualTimeline::decodeRange(path, 4000, 5000, VisualTimeline::Decoding::processorOnly);
        QVERIFY2(!processorFrames.empty(), qPrintable(file));
        QCOMPARE(cardFrames.size(), processorFrames.size());
        for (size_t i = 0; i < cardFrames.size(); ++i) {
            QCOMPARE(cardFrames[i].timeMs, processorFrames[i].timeMs);
            QVERIFY2(
                std::popcount(cardFrames[i].phash ^ processorFrames[i].phash) <= MAX_BITS_APART,
                qPrintable(QStringLiteral("%1: frame at %2 ms looks different").arg(file).arg(cardFrames[i].timeMs)));
        }
    }
}

// Studio intros, logos and recurring sets appear in hundreds of a library's videos: they must not make every two of
// those videos a candidate, each costing a frame by frame check, while a real cut copy among them is still found.
void TestPictureCuts::test_picturesManyVideosShareAreNoEvidence()
{
    std::mt19937_64 random(7);
    std::vector<uint64_t> intro(6);
    for (uint64_t& picture : intro)
        picture = random();
    // 30 videos open with the same intro, then show their own footage; the last one is cut from the first.
    constexpr int VIDEOS = 30;
    std::vector<std::vector<VisualTimeline::Sample>> timelines(VIDEOS);
    for (std::vector<VisualTimeline::Sample>& timeline : timelines) {
        for (uint32_t i = 0; i < intro.size(); ++i)
            timeline.push_back({i * 2000, intro[i]});
        for (uint32_t i = static_cast<uint32_t>(intro.size()); i < 120; ++i)
            timeline.push_back({i * 2000, random()});
    }
    for (uint32_t i = 0; i < 40; ++i)
        timelines[VIDEOS - 1][intro.size() + i].phash = timelines[0][60 + i].phash ^ (1ULL << (i % 64));

    std::vector<const std::vector<VisualTimeline::Sample>*> pointers;
    for (const auto& timeline : timelines)
        pointers.push_back(&timeline);
    const std::vector<std::pair<int, int>> candidates = VisualTimeline::candidatePairs(pointers);
    QCOMPARE(candidates, (std::vector<std::pair<int, int>>{{0, VIDEOS - 1}}));

    // Shared by a few videos only, the same pictures do count: two videos sharing a stretch are a candidate.
    std::vector<const std::vector<VisualTimeline::Sample>*> few(pointers.begin() + 1, pointers.begin() + 3);
    QCOMPARE(VisualTimeline::candidatePairs(few), (std::vector<std::pair<int, int>>{{0, 1}}));
}

// Many keyframes nearly identical at one offset settle a pair without decoding it again; anything less certain, such as
// a set filmed twice by a fixed camera (which looks alike at one offset too), must still be checked frame by frame.
void TestPictureCuts::test_onlyDecisiveKeyframesSkipTheFrameByFrameCheck()
{
    std::mt19937_64 random(11);
    std::vector<VisualTimeline::Sample> longer;
    for (uint32_t i = 0; i < 300; ++i)
        longer.push_back({i * 2000, random()});
    // A clip of 40 keyframes cut at 100 s, each picture a bit or two off, as after re-encoding.
    auto clipOf = [&](int keyframes, int bitsChanged) {
        std::vector<VisualTimeline::Sample> clip;
        for (uint32_t i = 0; i < static_cast<uint32_t>(keyframes); ++i) {
            uint64_t picture = longer[50 + i].phash;
            for (int bit = 0; bit < bitsChanged; ++bit)
                picture ^= 1ULL << ((i * 7 + static_cast<uint32_t>(bit) * 13) % 64);
            clip.push_back({i * 2000, picture});
        }
        return clip;
    };
    const int64_t longerMs = 600000;

    const std::vector<VisualTimeline::Sample> copy = clipOf(40, 2);
    const VisualTimeline::Alignment copyAlignment = VisualTimeline::align(longer, copy, longerMs, 80000);
    QVERIFY(copyAlignment.aligned);
    const std::optional<TrimmedCopyMatch> settled = TrimmedCopyFinder::settledByKeyframes(copyAlignment);
    QVERIFY(settled.has_value());
    QVERIFY(qAbs(settled->offsetMs - 100000) <= 2000);
    QVERIFY(settled->byPicture);

    // As many keyframes, but as far apart as two scenes of one set: frame by frame it goes.
    const VisualTimeline::Alignment lookAlike = VisualTimeline::align(longer, clipOf(40, 8), longerMs, 80000);
    QVERIFY(lookAlike.aligned);
    QVERIFY(!TrimmedCopyFinder::settledByKeyframes(lookAlike).has_value());

    // Nearly identical, but too few keyframes to be beyond doubt.
    const VisualTimeline::Alignment brief = VisualTimeline::align(longer, clipOf(8, 1), longerMs, 16000);
    QVERIFY(brief.aligned);
    QVERIFY(!TrimmedCopyFinder::settledByKeyframes(brief).has_value());

    // A room filmed by a fixed camera: every picture of it looks like every other within a few bits, so a clip from
    // another scene there lines up at some offset, yet looks about as much like many other moments.
    std::vector<VisualTimeline::Sample> room;
    const uint64_t roomPicture = random();
    auto inRoom = [&](uint32_t i) { return roomPicture ^ (1ULL << (i % 64)) ^ (1ULL << ((i * 5 + 3) % 64)); };
    for (uint32_t i = 0; i < 200; ++i)
        room.push_back({i * 2000, inRoom(i)});
    std::vector<VisualTimeline::Sample> otherScene;
    for (uint32_t i = 0; i < 40; ++i)
        otherScene.push_back({i * 2000, inRoom(i + 1000)});
    const VisualTimeline::Alignment sameRoom = VisualTimeline::align(room, otherScene, 400000, 80000);
    QVERIFY(!TrimmedCopyFinder::settledByKeyframes(sameRoom).has_value());

    // A set filmed again looks alike at many moments: dismissed without decoding, while copies never are.
    QVERIFY(TrimmedCopyFinder::clearlyLookAlike(sameRoom));
    QVERIFY(!TrimmedCopyFinder::clearlyLookAlike(copyAlignment));
    QVERIFY(!TrimmedCopyFinder::clearlyLookAlike(lookAlike)); // as far apart, but each at its own moment: checked

    // The fixtures: a re-encoded cut settles from its keyframes, two scenes of one set never do.
    const auto full = processed(QDir(_root).filePath(QStringLiteral("picture-cuts/p-full.mp4")));
    const auto cut = processed(QDir(_root).filePath(QStringLiteral("picture-cuts/p-cut-reencoded.mp4")));
    QVERIFY(TrimmedCopyFinder::settledByKeyframes(
                VisualTimeline::align(full->visualTimeline, cut->visualTimeline, full->duration, cut->duration))
                .has_value());
    const QString first = QDir(_root).filePath(QStringLiteral("picture-cuts/n-same-set-other-action.mp4"));
    const QString second = QDir(_root).filePath(QStringLiteral("picture-cuts/n-same-set-another-action.mp4"));
    const auto a = VisualTimeline::extract(first, VisualTimeline::Decoding::processorOnly).samples;
    const auto b = VisualTimeline::extract(second, VisualTimeline::Decoding::processorOnly).samples;
    QVERIFY(!TrimmedCopyFinder::settledByKeyframes(VisualTimeline::align(a, b, 60000, 60000)).has_value());
    QVERIFY(TrimmedCopyFinder::clearlyLookAlike(VisualTimeline::align(a, b, 60000, 60000)));
    for (const QString& clip : {QStringLiteral("p-cut-lossless.mp4"), QStringLiteral("p-cut-reencoded.mp4"),
                                QStringLiteral("p-cut-remaster.mp4"), QStringLiteral("p-two-parts.mp4")}) {
        const auto copy = processed(QDir(_root).filePath(QStringLiteral("picture-cuts/") + clip));
        QVERIFY2(!TrimmedCopyFinder::clearlyLookAlike(
                     VisualTimeline::align(full->visualTimeline, copy->visualTimeline, full->duration, copy->duration)),
                 qPrintable(clip));
    }
}

// The whole path with sound matching off: every clip cut from p-full.mp4 has other sound than it, so any match
// must come from pictures. Each must be found against the source at its cut position, and nothing may pair the
// look-alike negatives.
void TestPictureCuts::test_cutsWithOtherSoundAreFound()
{
    QVector<Video*> videos;
    std::vector<std::shared_ptr<Video>> owners;
    for (const QString& file : pictureFixtures) {
        auto video = processed(QDir(_root).filePath(QStringLiteral("picture-cuts/") + file));
        QVERIFY2(video, qPrintable(file));
        QVERIFY2(!video->visualTimeline.empty(), qPrintable(QStringLiteral("%1 has no picture timeline").arg(file)));
        videos.append(video.get());
        owners.push_back(std::move(video));
    }

    TrimmedCopyFinder::Progress progress;
    const TrimmedCopyMatches matches = TrimmedCopyFinder::find(videos, Prefs(), &progress);
    QCOMPARE(progress.done.load(), progress.total.load());

    struct Expected {
        QString clip;
        QList<int64_t> offsetsMs; // where the clip starts in p-full.mp4 (two-parts: either of its parts)
    };
    const QList<Expected> expected = {
        {QStringLiteral("p-cut-reencoded.mp4"), {12000}},
        {QStringLiteral("p-cut-lossless.mp4"), {20000}},
        {QStringLiteral("p-cut-remaster.mp4"), {30000}},
        {QStringLiteral("p-two-parts.mp4"), {5000, 20000}},
    };
    const QString full = videos[0]->_filePathName;
    for (const Expected& clip : expected) {
        const QString clipPath = QDir(_root).filePath(QStringLiteral("picture-cuts/") + clip.clip);
        const auto match = matches.find(full, clipPath);
        QVERIFY2(match.has_value(), qPrintable(QStringLiteral("Missed %1").arg(clip.clip)));
        QVERIFY(match->byPicture);
        // Pairs settled from keyframes alone know their offset to within the fixtures' keyframe spacing.
        const int64_t tolerance = match->offsetFromKeyframes ? KEYFRAME_OFFSET_TOLERANCE_MS : OFFSET_TOLERANCE_MS;
        bool nearExpected = false;
        for (const int64_t offset : clip.offsetsMs)
            nearExpected = nearExpected || qAbs(match->offsetMs - offset) <= tolerance;
        QVERIFY2(nearExpected,
                 qPrintable(QStringLiteral("%1 found at offset %2 ms").arg(clip.clip).arg(match->offsetMs)));
    }

    for (int left = 0; left < videos.size(); ++left)
        for (int right = left + 1; right < videos.size(); ++right) {
            const bool negative = pictureFixtures[left].startsWith(QStringLiteral("n-"))
                                  || pictureFixtures[right].startsWith(QStringLiteral("n-"));
            if (negative)
                QVERIFY2(
                    !matches.find(videos[left]->_filePathName, videos[right]->_filePathName).has_value(),
                    qPrintable(
                        QStringLiteral("Wrong pair: %1 <> %2").arg(pictureFixtures[left], pictureFixtures[right])));
        }
}

// Two scenes filmed in one room look alike at every moment, so their keyframes do line up; the frame by frame check
// must then reject them, because no single offset makes several moments of one match the other.
void TestPictureCuts::test_lookAlikeRoomIsRejectedFrameByFrame()
{
    const QString first = QDir(_root).filePath(QStringLiteral("picture-cuts/n-same-set-other-action.mp4"));
    const QString second = QDir(_root).filePath(QStringLiteral("picture-cuts/n-same-set-another-action.mp4"));
    const auto firstVideo = processed(first);
    const auto secondVideo = processed(second);
    QVERIFY(firstVideo && secondVideo);
    const VisualTimeline::Alignment alignment = VisualTimeline::align(
        firstVideo->visualTimeline, secondVideo->visualTimeline, firstVideo->duration, secondVideo->duration);
    QVERIFY2(alignment.aligned, "the look-alike scenes should line up by keyframes, otherwise this proves nothing");
    QVERIFY(!TrimmedCopyFinder::confirmTimeline(first, second, alignment).has_value());

    // And the real cut copy passes the same check.
    const QString full = QDir(_root).filePath(QStringLiteral("picture-cuts/p-full.mp4"));
    const QString clip = QDir(_root).filePath(QStringLiteral("picture-cuts/p-cut-remaster.mp4"));
    const auto fullVideo = processed(full);
    const auto clipVideo = processed(clip);
    QVERIFY(fullVideo && clipVideo);
    const VisualTimeline::Alignment copyAlignment = VisualTimeline::align(
        fullVideo->visualTimeline, clipVideo->visualTimeline, fullVideo->duration, clipVideo->duration);
    QVERIFY(copyAlignment.aligned);
    QVERIFY(TrimmedCopyFinder::confirmTimeline(full, clip, copyAlignment).has_value());
}

// Turning the picture pass on next to sound must not invent pairs among the sound fixtures: the two videos sharing
// an intro, and the video sharing a whole soundtrack with another picture, stay unmatched.
void TestPictureCuts::test_soundFixturesGainNoWrongPairs()
{
    const QDir soundDir(QDir(_root).filePath(QStringLiteral("trimmed")));
    QVector<Video*> videos;
    std::vector<std::shared_ptr<Video>> owners;
    for (const QString& file : soundDir.entryList({QStringLiteral("*.mp4")}, QDir::Files, QDir::Name)) {
        auto video = processed(soundDir.filePath(file), Prefs::NO_CACHE, QString(), true, true);
        QVERIFY2(video, qPrintable(file));
        videos.append(video.get());
        owners.push_back(std::move(video));
    }
    const TrimmedCopyMatches matches = TrimmedCopyFinder::find(videos, Prefs());
    for (int left = 0; left < videos.size(); ++left)
        for (int right = left + 1; right < videos.size(); ++right) {
            const QString l = QFileInfo(videos[left]->_filePathName).fileName();
            const QString r = QFileInfo(videos[right]->_filePathName).fileName();
            const bool sameContent = (l.startsWith(QStringLiteral("a-")) && r.startsWith(QStringLiteral("a-")))
                                     || (l.startsWith(QStringLiteral("f-")) && r.startsWith(QStringLiteral("f-")));
            if (!sameContent)
                QVERIFY2(!matches.find(videos[left]->_filePathName, videos[right]->_filePathName).has_value(),
                         qPrintable(QStringLiteral("Wrong pair: %1 <> %2").arg(l, r)));
        }
}

void TestPictureCuts::test_timelineIsCachedAndReused()
{
    QTemporaryDir cacheDir;
    QVERIFY(cacheDir.isValid());
    const QString cachePath = cacheDir.filePath(QStringLiteral("cache.db"));
    const QString path = QDir(_root).filePath(QStringLiteral("picture-cuts/p-cut-lossless.mp4"));

    const auto first = processed(path, Prefs::WITH_CACHE, cachePath);
    QVERIFY(first && !first->visualTimeline.empty());
    // CACHE_ONLY never decodes, so an equal timeline proves it came from the cache.
    const auto cached = processed(path, Prefs::CACHE_ONLY, cachePath);
    QVERIFY(cached);
    QCOMPARE(cached->visualTimeline.size(), first->visualTimeline.size());
    for (size_t i = 0; i < first->visualTimeline.size(); ++i) {
        QCOMPARE(cached->visualTimeline[i].timeMs, first->visualTimeline[i].timeMs);
        QCOMPARE(cached->visualTimeline[i].phash, first->visualTimeline[i].phash);
    }

    Prefs prefs;
    prefs.cacheFilePathName(cachePath);
    QVERIFY(Db::emptyAllDb(prefs));
    std::vector<VisualTimeline::Sample> afterEmpty;
    QVERIFY(!Db(cachePath).readVisualTimeline(path, afterEmpty));
}

// Stop must reach the minutes-long work inside one video, never leave a half-read timeline or soundtrack in the
// cache as if it were complete, and keep the offset copy search from starting new pairs.
void TestPictureCuts::test_stopInterruptsReadingAndSearch()
{
    QTemporaryDir cacheDir;
    QVERIFY(cacheDir.isValid());
    const QString cachePath = cacheDir.filePath(QStringLiteral("cache.db"));
    const QString path = QDir(_root).filePath(QStringLiteral("picture-cuts/p-full.mp4"));

    ScanControl::requestStop(true);
    const VisualTimeline::ExtractionResult timeline = VisualTimeline::extract(path);
    QVERIFY(timeline.samples.empty());
    QVERIFY(!timeline.error.isEmpty());
    const AudioFingerprint::ExtractionResult sound = AudioFingerprint::extractPeaks(path);
    QVERIFY(!sound.error.isEmpty());

    const auto stopped = processed(path, Prefs::WITH_CACHE, cachePath, true, true);
    QVERIFY(stopped); // the video itself is still usable for ordinary matching
    std::vector<VisualTimeline::Sample> cachedTimeline;
    std::vector<uint32_t> cachedPeaks;
    QVERIFY(!Db(cachePath).readVisualTimeline(path, cachedTimeline));
    QVERIFY(!Db(cachePath).readAudioPeaks(path, cachedPeaks));
    ScanControl::requestStop(false);

    // With timelines read normally, a stopped search reports no pair it did not finish checking.
    QVector<Video*> videos;
    std::vector<std::shared_ptr<Video>> owners;
    for (const QString& file : {QStringLiteral("p-full.mp4"), QStringLiteral("p-cut-reencoded.mp4")}) {
        auto video = processed(QDir(_root).filePath(QStringLiteral("picture-cuts/") + file));
        QVERIFY(video);
        videos.append(video.get());
        owners.push_back(std::move(video));
    }
    QCOMPARE(TrimmedCopyFinder::find(videos, Prefs()).size(), 1);
    ScanControl::requestStop(true);
    QCOMPARE(TrimmedCopyFinder::find(videos, Prefs()).size(), 0);
    ScanControl::requestStop(false);
}

// A 10-bit 8K video needs twice the card memory of an 8-bit one: on an RTX 5090 the card refused some 10-bit 8K
// decoders when 16 videos of any kind were allowed on it at once.
void TestPictureCuts::test_heavierVideosTakeMoreOfTheCard()
{
    QCOMPARE(HardwareDecoding::unitsFor(8192, 4096, 8), 1);
    QCOMPARE(HardwareDecoding::unitsFor(8192, 4096, 10), 2);
    QCOMPARE(HardwareDecoding::unitsFor(7680, 3840, 10), 2);
    QCOMPARE(HardwareDecoding::unitsFor(1920, 1080, 8), 1); // small videos still take a place
    QVERIFY(HardwareDecoding::unitsFor(16384, 8192, 10) <= HardwareDecoding::budgetUnits()); // never more than the card
    QCOMPARE(HardwareDecoding::unitsInUse(), 0);
}

QTEST_MAIN(TestPictureCuts)
#include "tst_picture_cuts.moc"
