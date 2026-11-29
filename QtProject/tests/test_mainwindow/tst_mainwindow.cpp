#include <QDir>
#include <QFile>
#include <QLineEdit>
#include <QPushButton>
#include <QRadioButton>
#include <QStatusBar>
#include <QTemporaryDir>
#include <QtTest>

#include <memory>

#ifdef Q_OS_WIN
#include <QtCore/qt_windows.h>
#endif

#include "../../app/mainwindow.h"
#include "../../app/videodiscovery.h"

// Discovery only looks at file names, so empty placeholder files describe a Photos library layout faithfully
// enough here and keep the fixture out of the repository.
class TestMainWindow : public QObject
{
    Q_OBJECT

  private slots:
    void init();
    void test_photosLibraryInsideScannedFolderOnlyYieldsOriginals();
    void test_photosLibrarySelectedDirectlyOnlyYieldsOriginals();
    void test_discoveryCanBeCancelled();
    void test_discoveryCanBeCancelledWhileSkippingNonVideos();
    void test_videoExtensionsMatchRegardlessOfCase();
    void test_hiddenEntriesAreSkipped();
    void test_loadVideoExtensionFilters();
    void test_processingTakesTurnsBetweenDrives();
    void test_emptyFolderScanLeavesNoSearchingMessage();

  private:
    std::unique_ptr<QTemporaryDir> _scanRoot;

    QString libraryPath() const;
    QString createFile(const QString& relativePath) const;
    QSet<QString> discoveredVideosIn(const QString& directoryPath) const;
};

void TestMainWindow::init()
{
    qSetMessagePattern("%{file}(%{line}) %{function}: %{message}");
    // A fresh tree per test function, so files staged by one case cannot show up in another.
    _scanRoot = std::make_unique<QTemporaryDir>();
    QVERIFY(_scanRoot->isValid());
}

QString TestMainWindow::libraryPath() const
{
    return QDir(_scanRoot->path()).filePath(QStringLiteral("Photos Library.photoslibrary"));
}

QString TestMainWindow::createFile(const QString& relativePath) const
{
    const QString absolutePath = QDir(_scanRoot->path()).filePath(relativePath);
    if (!QDir().mkpath(QFileInfo(absolutePath).absolutePath()))
        return {};
    QFile file(absolutePath);
    if (!file.open(QIODevice::WriteOnly))
        return {};
    file.close();
    return QFileInfo(absolutePath).canonicalFilePath();
}

QSet<QString> TestMainWindow::discoveredVideosIn(const QString& directoryPath) const
{
    return discoverVideos({directoryPath}, {QStringLiteral("*.mp4"), QStringLiteral("*.mov")}).videos;
}

void TestMainWindow::test_photosLibraryInsideScannedFolderOnlyYieldsOriginals()
{
    const QString originalVideo = createFile(QStringLiteral("Photos Library.photoslibrary/originals/4/kept.mov"));
    const QString plainVideo = createFile(QStringLiteral("Movies/holiday.mp4"));
    QVERIFY(!originalVideo.isEmpty());
    QVERIFY(!plainVideo.isEmpty());
    // resources/ is where a real library keeps its hundreds of thousands of derivatives and thumbnails.
    QVERIFY(
        !createFile(QStringLiteral("Photos Library.photoslibrary/resources/derivatives/4/kept_1_105_c.mov")).isEmpty());
    QVERIFY(!createFile(QStringLiteral("Photos Library.photoslibrary/private/com.apple.Photos/cached.mp4")).isEmpty());
    // A library with no originals/ holds nothing the scan would accept, so none of it should be walked either.
    QVERIFY(!createFile(QStringLiteral("Empty Library.photoslibrary/resources/derivatives/orphan.mov")).isEmpty());

    QCOMPARE(discoveredVideosIn(_scanRoot->path()), QSet<QString>({originalVideo, plainVideo}));
}

void TestMainWindow::test_photosLibrarySelectedDirectlyOnlyYieldsOriginals()
{
    // The Apple Photos browse button puts the .photoslibrary bundle itself in the scan list.
    const QString originalVideo = createFile(QStringLiteral("Photos Library.photoslibrary/originals/1/kept.mp4"));
    QVERIFY(!originalVideo.isEmpty());
    QVERIFY(!createFile(QStringLiteral("Photos Library.photoslibrary/resources/renders/kept_rendered.mp4")).isEmpty());

    QCOMPARE(discoveredVideosIn(libraryPath()), QSet<QString>({originalVideo}));
}

void TestMainWindow::test_discoveryCanBeCancelled()
{
    const QString firstVideo = createFile(QStringLiteral("Movies/first.mp4"));
    QVERIFY(!firstVideo.isEmpty());
    QVERIFY(!createFile(QStringLiteral("Movies/second.mp4")).isEmpty());

    const VideoDiscoveryResult result =
        discoverVideos({_scanRoot->path()}, {QStringLiteral("*.mp4")}, [](int, const QString&) { return false; });

    QVERIFY(result.cancelled);
    QVERIFY(result.videos.isEmpty());
}

// A folder can hold far more non-video files than videos, and skipping those must not delay a Stop request: name
// filters handed to QDirIterator would be applied inside hasNext(), hiding the whole enumeration behind one call.
void TestMainWindow::test_discoveryCanBeCancelledWhileSkippingNonVideos()
{
    QVERIFY(!createFile(QStringLiteral("Movies/first.mp4")).isEmpty());
    for (int index = 0; index < 50; index++)
        QVERIFY(!createFile(QStringLiteral("Movies/note%1.txt").arg(index)).isEmpty());

    int reportedEntries = 0;
    const VideoDiscoveryResult result =
        discoverVideos({_scanRoot->path()}, {QStringLiteral("*.mp4")}, [&reportedEntries](int, const QString&) {
            reportedEntries++;
            // Cancel partway through the folder, once enumeration is under way but well before the last entry.
            return reportedEntries < 10;
        });

    QVERIFY(result.cancelled);
    QCOMPARE(reportedEntries, 10);
}

void TestMainWindow::test_videoExtensionsMatchRegardlessOfCase()
{
    const QString shouting = createFile(QStringLiteral("Movies/HOLIDAY.MP4"));
    const QString mixed = createFile(QStringLiteral("Movies/Trip.Mov"));
    QVERIFY(!shouting.isEmpty());
    QVERIFY(!mixed.isEmpty());
    QVERIFY(!createFile(QStringLiteral("Movies/notes.TXT")).isEmpty());

    QCOMPARE(discoveredVideosIn(_scanRoot->path()), QSet<QString>({shouting, mixed}));
}

// Hidden files and folders are left alone, as the recursive QDirIterator did: a scan of a home folder must not walk
// into the trash and rediscover what the app itself moved there.
void TestMainWindow::test_hiddenEntriesAreSkipped()
{
    QVERIFY(!createFile(QStringLiteral(".private/cache/video.mp4")).isEmpty());
    QVERIFY(!createFile(QStringLiteral(".Trash/trashed.mp4")).isEmpty());
    const QString hiddenVideo = createFile(QStringLiteral("Movies/.hidden.mov"));
    QVERIFY(!hiddenVideo.isEmpty());
    const QStringList hiddenEntries = {QDir(_scanRoot->path()).filePath(QStringLiteral(".private")),
                                       QDir(_scanRoot->path()).filePath(QStringLiteral(".Trash")), hiddenVideo};
    for (const QString& path : hiddenEntries) {
#ifdef Q_OS_WIN
        // A leading dot is not a hidden entry on Windows: exercise QDir's native hidden-attribute filter.
        const std::wstring nativePath = QDir::toNativeSeparators(path).toStdWString();
        const DWORD attributes = GetFileAttributesW(nativePath.c_str());
        QVERIFY(attributes != INVALID_FILE_ATTRIBUTES);
        QVERIFY(SetFileAttributesW(nativePath.c_str(), attributes | FILE_ATTRIBUTE_HIDDEN));
#endif
        QVERIFY(QFileInfo(path).isHidden());
    }
    const QString normal = createFile(QStringLiteral("Movies/normal.mp4"));
    QVERIFY(!normal.isEmpty());

    QCOMPARE(discoveredVideosIn(_scanRoot->path()), QSet<QString>({normal}));
}

// Scanning several drives at once must not read one drive at a time: each drive's videos stay alphabetical, the
// queue takes turns between drives so all of them are read at the same time, and a spinning drive never has more
// videos read at once than its limit.
void TestMainWindow::test_processingTakesTurnsBetweenDrives()
{
    const QStringList videos = {
        QStringLiteral("B:/vr/b2.mp4"), QStringLiteral("A:/vr/a3.mp4"), QStringLiteral("A:/family/A1.mp4"),
        QStringLiteral("B:/vr/b1.mp4"), QStringLiteral("A:/vr/a2.mp4"), QStringLiteral("C:/c1.mp4"),
    };
    const auto driveOf = [](const QString& path) { return path.left(3); };
    const auto noLimit = [](const QString&) { return 0; };

    ProcessingQueue unlimited(videos, driveOf, noLimit);
    QStringList order;
    for (QString next = unlimited.takeNext(); !next.isEmpty(); next = unlimited.takeNext())
        order.append(next);
    QCOMPARE(order, QStringList({QStringLiteral("A:/family/A1.mp4"), QStringLiteral("B:/vr/b1.mp4"),
                                 QStringLiteral("C:/c1.mp4"), QStringLiteral("A:/vr/a2.mp4"),
                                 QStringLiteral("B:/vr/b2.mp4"), QStringLiteral("A:/vr/a3.mp4")}));
    QVERIFY(unlimited.allTaken());
    QVERIFY(unlimited.limitedDrives().isEmpty());

    // A: spins and may read one video at a time while other drives have videos: after its first, only theirs are
    // handed out until it finishes.
    const QStringList moreOnB = videos + QStringList({QStringLiteral("B:/vr/b3.mp4"), QStringLiteral("B:/vr/b4.mp4")});
    ProcessingQueue limited(moreOnB, driveOf,
                            [](const QString& drive) { return drive == QStringLiteral("A:/") ? 1 : 0; });
    QCOMPARE(limited.limitedDrives().size(), 1);
    QCOMPARE(limited.takeNext(), QStringLiteral("A:/family/A1.mp4"));
    QCOMPARE(limited.takeNext(), QStringLiteral("B:/vr/b1.mp4"));
    QCOMPARE(limited.takeNext(), QStringLiteral("C:/c1.mp4"));
    QCOMPARE(limited.takeNext(), QStringLiteral("B:/vr/b2.mp4")); // A: is busy
    limited.finished(QStringLiteral("A:/family/A1.mp4"));
    QCOMPARE(limited.takeNext(), QStringLiteral("A:/vr/a2.mp4"));
    QCOMPARE(limited.takeNext(), QStringLiteral("B:/vr/b3.mp4")); // A: is busy again
    QCOMPARE(limited.takeNext(), QStringLiteral("B:/vr/b4.mp4"));
    // Only A: has videos left now: its limit no longer holds, as it would only leave threads idle.
    QCOMPARE(limited.takeNext(), QStringLiteral("A:/vr/a3.mp4"));
    QVERIFY(limited.allTaken());
    QCOMPARE(limited.takeNext(), QString());

    // Real paths resolve to their drive, and asking whether it spins must not fail.
    QTemporaryDir folder;
    QVERIFY(folder.isValid());
    const QString root = storageRootOf(folder.filePath(QStringLiteral("x.mp4")));
    QVERIFY(!root.isEmpty());
    QVERIFY(maxVideosAtOnceOn(root) >= 0);
}

void TestMainWindow::test_loadVideoExtensionFilters()
{
    const QStringList filters = loadVideoExtensionFilters();
    QVERIFY(filters.contains(QStringLiteral("*.mp4")));
    QVERIFY(filters.contains(QStringLiteral("*.mov")));
    QVERIFY(!filters.contains(QString()));
}

// Discovery runs on a worker thread, so the window has to settle back to an idle state on its own. A folder with no
// videos is the path that skips processing entirely, which is exactly where a leftover progress message would show up.
void TestMainWindow::test_emptyFolderScanLeavesNoSearchingMessage()
{
    QVERIFY(!createFile(QStringLiteral("Documents/notes.txt")).isEmpty());

    MainWindow window;
    window.show();
    auto* noCache = window.findChild<QRadioButton*>(QStringLiteral("radio_UseCacheNo"));
    auto* directoryBox = window.findChild<QLineEdit*>(QStringLiteral("directoryBox"));
    auto* findDuplicates = window.findChild<QPushButton*>(QStringLiteral("findDuplicates"));
    auto* statusBar = window.findChild<QStatusBar*>(QStringLiteral("statusBar"));
    QVERIFY(noCache);
    QVERIFY(directoryBox);
    QVERIFY(findDuplicates);
    QVERIFY(statusBar);

    noCache->click();
    directoryBox->setText(QDir(_scanRoot->path()).filePath(QStringLiteral("Documents")));
    findDuplicates->click();
    QTRY_COMPARE_WITH_TIMEOUT(findDuplicates->text(), QStringLiteral("Find duplicates"), 30000);

    QCOMPARE(statusBar->currentMessage(), QString());
    QVERIFY(directoryBox->isEnabled());

    window.close();
    QCoreApplication::processEvents();
}

QTEST_MAIN(TestMainWindow)

#include "tst_mainwindow.moc"
