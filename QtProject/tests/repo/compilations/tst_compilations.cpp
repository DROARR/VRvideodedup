#include <QDir>
#include <QFileInfo>
#include <QtTest>

#include "../../../app/compilationfinder.h"
#include "../../../app/prefs.h"
#include "../../../app/trimmedcopyfinder.h"
#include "../../../app/video.h"

#include <memory>
#include <random>

// Finding compilations: end to end on samples/videos/compilations (made by its generate-fixtures.sh), with the
// picture cut fixtures as negatives, and on built timelines for the cases real fixtures would make too large: an
// original whose parts went into several compilations, a clip cut from a longer video, and scenes filmed in one room.
namespace
{
const QStringList compilationFixtures = {
    QStringLiteral("compilations/c-compilation.mp4"),
    QStringLiteral("compilations/c-source-1.mp4"),
    QStringLiteral("compilations/c-source-2.mp4"),
    QStringLiteral("compilations/c-source-3.mp4"),
};
const QStringList negativeFixtures = {
    QStringLiteral("picture-cuts/p-full.mp4"),
    QStringLiteral("picture-cuts/p-cut-reencoded.mp4"),
    QStringLiteral("picture-cuts/p-two-parts.mp4"),
    QStringLiteral("picture-cuts/n-other-region.mp4"),
    QStringLiteral("picture-cuts/n-same-set-other-action.mp4"),
};
constexpr qint64 FIXTURE_BYTES_BUDGET = 400000;
constexpr int64_t KEYFRAME_OFFSET_TOLERANCE_MS = 3000;

QString samplesRoot()
{
    QDir candidate(QDir::currentPath());
    while (!candidate.exists(QStringLiteral("samples/videos/compilations/generate-fixtures.sh")))
        if (!candidate.cdUp())
            return {};
    return candidate.absoluteFilePath(QStringLiteral("samples/videos"));
}

using VisualTimeline::Sample;

// A video of distinct moments: one keyframe a second, each its own picture.
std::vector<Sample> distinctMoments(int seconds, std::mt19937_64& random)
{
    std::vector<Sample> samples;
    for (int second = 0; second < seconds; ++second)
        samples.push_back({static_cast<uint32_t>(second * 1000), random()});
    return samples;
}

// A re-encode of a stretch: the same moments a few bits apart, keyframes landing half a second later.
std::vector<Sample> stretchOf(const std::vector<Sample>& source, int fromSecond, int seconds, uint32_t startMs,
                              std::mt19937_64& random)
{
    std::vector<Sample> samples;
    for (int second = 0; second < seconds; ++second) {
        uint64_t phash = source[static_cast<size_t>(fromSecond + second)].phash;
        for (int flip = static_cast<int>(random() % 4); flip > 0; --flip)
            phash ^= 1ULL << (random() % 64);
        samples.push_back({startMs + static_cast<uint32_t>(second * 1000 + 500), phash});
    }
    return samples;
}

std::vector<Sample> joined(std::initializer_list<std::vector<Sample>> parts)
{
    std::vector<Sample> samples;
    for (const auto& part : parts)
        samples.insert(samples.end(), part.begin(), part.end());
    return samples;
}
} // namespace

class TestCompilations : public QObject
{
    Q_OBJECT

  private slots:
    void initTestCase();
    void cleanup();
    void test_fixturesAndSizeBudget();
    void test_compilationIsFoundWithItsSources();
    void test_originalsCutsAndLookAlikesAreNotCompilations();

  private:
    std::shared_ptr<Video> processed(const QString& file) const;
    QString _root;
};

void TestCompilations::initTestCase()
{
    _root = samplesRoot();
    QVERIFY2(!_root.isEmpty(), "Could not find samples/videos/compilations");
}

void TestCompilations::cleanup()
{
    Prefs().resetSettings();
}

std::shared_ptr<Video> TestCompilations::processed(const QString& file) const
{
    Prefs prefs;
    prefs.resetSettings();
    prefs.thumbnailsMode(cutEnds);
    prefs.useCacheOption(Prefs::NO_CACHE);
    prefs.detectCutCopiesByPicture(true);
    auto video = std::make_shared<Video>(prefs, QDir(_root).filePath(file));
    const Video::ProcessingResult result = video->process();
    if (!result.success)
        qWarning() << file << "failed:" << result.errorMsg;
    return result.success ? video : nullptr;
}

void TestCompilations::test_fixturesAndSizeBudget()
{
    qint64 total = 0;
    for (const QString& file : compilationFixtures) {
        const QFileInfo info(QDir(_root).filePath(file));
        QVERIFY2(info.isFile(), qPrintable(QStringLiteral("Missing fixture %1").arg(info.filePath())));
        total += info.size();
    }
    QVERIFY2(total <= FIXTURE_BYTES_BUDGET,
             qPrintable(QStringLiteral("Compilation fixtures use %1 bytes; budget is %2").arg(total).arg(
                 FIXTURE_BYTES_BUDGET)));
}

// The whole scan path: a compilation of 25 s from each of three videos is reported once, with all three, and paired
// with each at the offset its stretch has; cut copies and look-alikes among the negatives are not compilations.
void TestCompilations::test_compilationIsFoundWithItsSources()
{
    QVector<Video*> videos;
    std::vector<std::shared_ptr<Video>> owners;
    for (const QString& file : compilationFixtures + negativeFixtures) {
        auto video = processed(file);
        QVERIFY2(video, qPrintable(file));
        QVERIFY2(video->visualTimeline.size() >= (compilationFixtures.contains(file) ? 30U : 3U), qPrintable(file));
        videos.append(video.get());
        owners.push_back(std::move(video));
    }
    TrimmedCopyFinder::Progress progress;
    const TrimmedCopyMatches matches = TrimmedCopyFinder::find(videos, Prefs(), &progress);
    QCOMPARE(progress.done.load(), progress.total.load());

    for (const CompilationSummary& reported : matches.compilations())
        qInfo() << "Compilation" << QFileInfo(reported.file).fileName() << reported.coveragePercent << "% from"
                << reported.sources << (reported.mayBeOriginal ? "(may be an original)" : "");
    QCOMPARE(static_cast<int>(matches.compilations().size()), 1);
    const CompilationSummary& found = matches.compilations().front();
    const QString compilation = videos[0]->_filePathName;
    QCOMPARE(found.file, compilation);
    QVERIFY(!found.mayBeOriginal);
    QVERIFY2(found.coveragePercent >= 85, qPrintable(QString::number(found.coveragePercent)));
    QCOMPARE(QSet<QString>(found.sources.begin(), found.sources.end()),
             QSet<QString>({videos[1]->_filePathName, videos[2]->_filePathName, videos[3]->_filePathName}));

    // Compilation time = source time + offset: its pieces start at 0, 25 and 50 s, taken from 5, 15 and 2 s.
    const int64_t expectedOffsets[] = {-5000, 10000, 48000};
    for (int source = 1; source <= 3; ++source) {
        const auto match = matches.find(compilation, videos[source]->_filePathName);
        QVERIFY(match.has_value());
        QCOMPARE(match->compilationFile, compilation);
        QCOMPARE(match->compilationSources, 3);
        QVERIFY2(std::abs(match->offsetMs - expectedOffsets[source - 1]) <= KEYFRAME_OFFSET_TOLERANCE_MS,
                 qPrintable(QStringLiteral("source %1 at %2 ms").arg(source).arg(match->offsetMs)));
        QVERIFY2(match->overlapMs >= 18000 && match->overlapMs <= 30000, qPrintable(QString::number(match->overlapMs)));
    }
    // The sources share nothing with one another.
    QVERIFY(!matches.find(videos[1]->_filePathName, videos[2]->_filePathName));
    QVERIFY(!matches.find(videos[2]->_filePathName, videos[3]->_filePathName));
}

void TestCompilations::test_originalsCutsAndLookAlikesAreNotCompilations()
{
    std::mt19937_64 random(20261130);
    // An original of 5 minutes, three compilations each holding a different minute of it and a minute of another
    // original, and a clip cut from it.
    const std::vector<Sample> original = distinctMoments(300, random);
    std::vector<std::vector<Sample>> others;
    for (int i = 0; i < 3; ++i)
        others.push_back(distinctMoments(200, random));
    std::vector<std::vector<Sample>> compilations;
    for (int i = 0; i < 3; ++i)
        compilations.push_back(joined({stretchOf(original, 60 * i, 60, 0, random),
                                       stretchOf(others[static_cast<size_t>(i)], 30, 60, 60000, random)}));
    const std::vector<Sample> cut = stretchOf(original, 100, 90, 0, random);
    // Three scenes filmed in one room: every moment of each looks like every moment of the others.
    const uint64_t room = random();
    std::vector<std::vector<Sample>> sameRoom(3);
    for (auto& scene : sameRoom)
        for (int second = 0; second < 120; ++second) {
            uint64_t phash = room;
            for (int flip = 0; flip < 3; ++flip)
                phash ^= 1ULL << (random() % 64);
            scene.push_back({static_cast<uint32_t>(second * 1000), phash});
        }

    std::vector<CompilationFinder::Timeline> timelines;
    auto add = [&](const QString& name, const std::vector<Sample>& samples) {
        timelines.push_back({name, static_cast<int64_t>(samples.back().timeMs) + 1000, &samples});
    };
    add(QStringLiteral("original"), original);
    for (int i = 0; i < 3; ++i) {
        add(QStringLiteral("other %1").arg(i), others[static_cast<size_t>(i)]);
        add(QStringLiteral("compilation %1").arg(i), compilations[static_cast<size_t>(i)]);
        add(QStringLiteral("same room %1").arg(i), sameRoom[static_cast<size_t>(i)]);
    }
    add(QStringLiteral("cut"), cut);

    QStringList reported;
    for (const CompilationFinder::Compilation& compilation : CompilationFinder::find(timelines)) {
        const QString name = timelines[static_cast<size_t>(compilation.video)].file;
        if (name.startsWith(QStringLiteral("compilation"))) {
            QVERIFY2(!compilation.mayBeOriginal, qPrintable(name));
            // Its two sources; the clip cut from the original is one too when it holds 15 s or more of the same
            // minute, as it does for the middle compilation.
            QStringList sources;
            for (const CompilationFinder::Source& source : compilation.sources)
                sources.append(timelines[static_cast<size_t>(source.video)].file);
            QVERIFY2(sources.contains(QStringLiteral("original")), qPrintable(sources.join(", ")));
            QVERIFY2(sources.contains(QStringLiteral("other ") + name.back()), qPrintable(sources.join(", ")));
            for (const QString& source : sources)
                QVERIFY2(source == QStringLiteral("original") || source.startsWith(QStringLiteral("other "))
                             || source == QStringLiteral("cut"),
                         qPrintable(sources.join(", ")));
            continue;
        }
        // The original is covered by the compilations as a compilation is by its sources: it may be reported, but
        // only as possibly an original, so that the person looks before deleting it.
        if (name == QStringLiteral("original") && compilation.mayBeOriginal)
            continue;
        reported.append(name);
    }
    QVERIFY2(reported.isEmpty(), qPrintable(QStringLiteral("Wrongly reported: %1").arg(reported.join(", "))));

    // And all three compilations are found.
    int compilationsFound = 0;
    for (const CompilationFinder::Compilation& compilation : CompilationFinder::find(timelines))
        if (timelines[static_cast<size_t>(compilation.video)].file.startsWith(QStringLiteral("compilation")))
            ++compilationsFound;
    QCOMPARE(compilationsFound, 3);
}

QTEST_MAIN(TestCompilations)
#include "tst_compilations.moc"
