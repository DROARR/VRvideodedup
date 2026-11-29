#ifndef VIDEODISCOVERY_H
#define VIDEODISCOVERY_H

#include <QSet>
#include <QString>
#include <QStringList>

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

// The order videos are processed in: alphabetical within each drive, taking turns between drives.
// Why: reading picture timelines with the processing done on the graphics card left one external SSD 100% busy
// while card and processor idled. Alphabetical order puts all of one drive's videos first, so every thread waited
// on that drive; taking turns spreads the threads over all scanned drives, which read at the same time. Keeping
// each drive's videos alphabetical keeps scans reproducible.
QStringList processingOrder(const QStringList& videos,
                            const std::function<QString(const QString&)>& driveOf = storageRootOf);

#endif // VIDEODISCOVERY_H
