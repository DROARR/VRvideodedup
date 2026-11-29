#ifndef VIDEODISCOVERY_H
#define VIDEODISCOVERY_H

#include <QHash>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVector>

#include <functional>

struct VideoDiscoveryResult {
    QSet<QString> videos;
    QStringList missingDirectories;
    bool cancelled = false;
};

using VideoDiscoveryProgress = std::function<bool(int videoCount, const QString& path)>;

// Loads the "*.ext" filters bundled in extensions.ini. Keeping parsing beside discovery gives the app and corpus
// tests one definition of which files are videos.
QStringList loadVideoExtensionFilters();

// extensionFilters holds the "*.ext" globs from extensions.ini; only the extension part is significant and it is
// matched case-insensitively. reportProgress is called for every entry seen and stops the walk when it returns false.
VideoDiscoveryResult discoverVideos(const QStringList& directories, const QStringList& extensionFilters,
                                    const VideoDiscoveryProgress& reportProgress = {});

// The drive (storage volume) a video is read from, e.g. "A:/" on Windows.
QString storageRootOf(const QString& filePathName);

// How many videos may be read from a drive at once; 0 for no limit beyond the scan's threads.
// Why: a spinning disk moves its head between every file being read, so many videos read from one at once mostly wait
// on head movement; three at a time keep it reading while the others' pictures are processed (measured on 8 USB
// hard disks scanned together: two at a time left each disk only ~20% busy). Solid state drives have
// no head and serve many reads at once well, so they are not limited. Only Windows tells which drives spin; elsewhere
// no drive is limited.
int maxVideosAtOnceOn(const QString& storageRoot);

// Hands out videos to process: alphabetical within each drive, taking turns between drives, and never more videos
// from one drive at once than it suits while other drives have videos left.
// Why: reading picture timelines, with the decoding done on the graphics card, left one external drive 100% busy
// while card and processor idled. Alphabetical order put all of one drive's videos first, so every thread waited on
// that drive; taking turns spreads the threads over all scanned drives, which read at the same time. Keeping each
// drive's videos alphabetical keeps scans reproducible.
class ProcessingQueue
{
  public:
    using DriveOf = std::function<QString(const QString& filePathName)>;
    using MaxAtOnceOn = std::function<int(const QString& drive)>;

    explicit ProcessingQueue(const QStringList& videos, const DriveOf& driveOf = storageRootOf,
                             const MaxAtOnceOn& maxAtOnceOn = maxVideosAtOnceOn);

    // The next video to start, or empty when none can start now (all handed out, or their drives are busy).
    QString takeNext();
    // A video handed out by takeNext() is done, freeing a place on its drive.
    void finished(const QString& video);
    bool allTaken() const { return _taken == _total; }
    // Drives limited to fewer videos at once, with their limit, for the log.
    QStringList limitedDrives() const;

  private:
    struct Drive {
        QString root;
        QStringList videos;
        qsizetype next = 0;
        int reading = 0;
        int maxAtOnce = 0;
    };
    QVector<Drive> _drives;
    QHash<QString, int> _driveOfVideo;
    qsizetype _turn = 0;
    qsizetype _taken = 0;
    qsizetype _total = 0;
};

#endif // VIDEODISCOVERY_H
