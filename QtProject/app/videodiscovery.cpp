#include "videodiscovery.h"

#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QRegularExpression>
#include <QStorageInfo>
#include <QTextStream>

#ifdef Q_OS_WIN
#include <QtCore/qt_windows.h>
#include <winioctl.h>

#include <string>
#endif

namespace
{
// Photos keeps a derivative and a thumbnail for every asset, so a real library holds hundreds of thousands of files
// under resources/ while only originals/ can hold a video worth reviewing: Video::internalProcess rejects anything
// outside originals/ as a derivative. Enumerating the rest froze the UI for around 25s on a 440k entry library and
// every one of those entries was then discarded, so the whole library is replaced by its originals/ folder.
// A library without originals/ holds nothing we would accept, hence an empty result rather than a full walk.
QStringList directoriesToScanFor(const QDir& dir)
{
    if (!dir.dirName().endsWith(QStringLiteral(".photoslibrary")))
        return {dir.path()};

    const QString originals = dir.filePath(QStringLiteral("originals"));
    if (!QFileInfo(originals).isDir())
        return {};
    return {originals};
}

// extensions.ini holds plain extension globs that MainWindow::loadExtensions normalizes to "*.ext", so a suffix set
// carries the same meaning as handing those globs to QDirIterator. Matching them here instead is what lets the walk
// observe cancellation on every entry: QDirIterator applies name filters inside hasNext(), so a folder holding many
// non-video files would otherwise be skipped past inside one call that no Stop request can interrupt. It also replaces
// one wildcard match per filter per file, over forty of them, with a single hash lookup, and makes matching
// case-insensitive everywhere rather than only where the filesystem happens to be.
QSet<QString> videoSuffixesFrom(const QStringList& extensionFilters)
{
    QSet<QString> suffixes;
    for (const QString& filter : extensionFilters) {
        const QString suffix = filter.mid(filter.lastIndexOf(u'.') + 1).toLower();
        // An empty suffix would match every extensionless file, so a malformed filter drops out instead.
        if (!suffix.isEmpty())
            suffixes.insert(suffix);
    }
    return suffixes;
}
} // namespace

QStringList loadVideoExtensionFilters()
{
    QFile file(QStringLiteral(":/extensions.ini"));
    if (!file.open(QIODevice::ReadOnly))
        return {};

    QStringList filters;
    QTextStream text(&file);
    while (!text.atEnd()) {
        QString line = text.readLine();
        if (line.startsWith(u';') || line.isEmpty())
            continue;
        filters.append(line.replace(QRegularExpression(QStringLiteral("\\*?\\.")), QStringLiteral("*."))
                           .split(u' ', Qt::SkipEmptyParts));
    }
    return filters;
}

VideoDiscoveryResult discoverVideos(const QStringList& directories, const QStringList& extensionFilters,
                                    const VideoDiscoveryProgress& reportProgress)
{
    VideoDiscoveryResult result;
    QStringList remainingDirectories;

    for (QString directoryPath : directories) {
        directoryPath.remove(QStringLiteral("\""));
        if (directoryPath.trimmed().isEmpty())
            continue;
        const QDir directory(directoryPath);
        if (!directory.exists()) {
            result.missingDirectories.append(QDir::toNativeSeparators(directory.path()));
            continue;
        }
        remainingDirectories.append(directoriesToScanFor(directory));
    }

    const QSet<QString> videoSuffixes = videoSuffixesFrom(extensionFilters);

    while (!remainingDirectories.isEmpty()) {
        const QString folder = remainingDirectories.takeLast();
        // Reported before the folder is opened so an empty or unreadable folder still answers a Stop request.
        if (reportProgress && !reportProgress(result.videos.size(), folder)) {
            result.cancelled = true;
            return result;
        }

        // One pass per folder. Subdirectories is omitted so a .photoslibrary can be replaced by originals/ instead
        // of walking resources/. Symlinked folders are left alone, which also prevents recursion cycles.
        // Hidden entries are skipped, as QDir's default filter and the recursive QDirIterator it replaced always did.
        // That keeps the app out of trash folders (~/.Trash, ~/.local/share/Trash), where it would rediscover the
        // duplicates it trashed itself and pit them against the copies it kept.
        QDirIterator iter(folder, QDir::Dirs | QDir::Files | QDir::NoDotAndDotDot);
        while (iter.hasNext()) {
            const QFileInfo entry = iter.nextFileInfo();
            const bool isDirectory = entry.isDir();
            const bool isVideo = !isDirectory && videoSuffixes.contains(entry.suffix().toLower());

            QString reportedPath = folder;
            if (isVideo) {
                reportedPath = entry.canonicalFilePath();
                result.videos.insert(reportedPath);
            }
            else if (isDirectory && !entry.isSymLink())
                remainingDirectories.append(directoriesToScanFor(QDir(entry.filePath())));

            // Every entry is reported, videos and skipped files alike, so a folder full of non-video files cannot
            // hold off a Stop request until its enumeration ends.
            if (reportProgress && !reportProgress(result.videos.size(), reportedPath)) {
                result.cancelled = true;
                return result;
            }
        }
    }

    return result;
}

QString storageRootOf(const QString& filePathName)
{
    const QStorageInfo storage(QFileInfo(filePathName).absolutePath());
    return storage.isValid() ? storage.rootPath() : QString();
}

int maxVideosAtOnceOn(const QString& storageRoot)
{
    constexpr int MAX_VIDEOS_AT_ONCE_ON_SPINNING_DRIVE = 3;
#ifdef Q_OS_WIN
    // "A:/" -> "\\.\A:"; network shares and folders mounted without a letter are not checked.
    if (storageRoot.size() < 2 || storageRoot[1] != QLatin1Char(':'))
        return 0;
    const std::wstring volume = L"\\\\.\\" + storageRoot.left(2).toStdWString();
    // No access rights are needed to ask a volume about its device, so this works without administrator rights.
    const HANDLE handle =
        CreateFileW(volume.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return 0;
    STORAGE_PROPERTY_QUERY query{};
    query.PropertyId = StorageDeviceSeekPenaltyProperty;
    query.QueryType = PropertyStandardQuery;
    DEVICE_SEEK_PENALTY_DESCRIPTOR seekPenalty{};
    DWORD returned = 0;
    const bool answered = DeviceIoControl(handle, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query), &seekPenalty,
                                          sizeof(seekPenalty), &returned, nullptr)
                          && returned >= sizeof(seekPenalty);
    CloseHandle(handle);
    return answered && seekPenalty.IncursSeekPenalty ? MAX_VIDEOS_AT_ONCE_ON_SPINNING_DRIVE : 0;
#else
    Q_UNUSED(storageRoot)
    Q_UNUSED(MAX_VIDEOS_AT_ONCE_ON_SPINNING_DRIVE)
    return 0;
#endif
}

ProcessingQueue::ProcessingQueue(const QStringList& videos, const DriveOf& driveOf, const MaxAtOnceOn& maxAtOnceOn)
{
    QStringList sorted = videos;
    sorted.sort(Qt::CaseInsensitive);
    // One drive lookup per folder rather than per video: a library holds tens of thousands of videos in far fewer
    // folders.
    QHash<QString, int> driveOfFolder;
    QHash<QString, int> driveOfRoot;
    for (const QString& video : sorted) {
        const QString folder = QFileInfo(video).path();
        auto known = driveOfFolder.constFind(folder);
        if (known == driveOfFolder.constEnd()) {
            const QString root = driveOf(video);
            auto drive = driveOfRoot.constFind(root);
            if (drive == driveOfRoot.constEnd()) {
                drive = driveOfRoot.insert(root, static_cast<int>(_drives.size()));
                _drives.append({root, {}, 0, 0, maxAtOnceOn(root)});
            }
            known = driveOfFolder.insert(folder, *drive);
        }
        _drives[*known].videos.append(video);
        _driveOfVideo.insert(video, *known);
    }
    _total = sorted.size();
}

QString ProcessingQueue::takeNext()
{
    // A drive's limit only holds while another drive has videos left to give the threads instead. Once one drive is
    // all that is left (the end of every scan, or a scan of one drive), keeping its limit only idled the machine:
    // the end of an 8 drive scan ran 3 videos at a time on one disk, the processor nearly idle, for hours.
    qsizetype drivesWithVideosLeft = 0;
    for (const Drive& drive : _drives)
        if (drive.next < drive.videos.size())
            ++drivesWithVideosLeft;
    const bool limitsApply = drivesWithVideosLeft > 1;
    for (qsizetype tried = 0; tried < _drives.size(); ++tried) {
        Drive& drive = _drives[(_turn + tried) % _drives.size()];
        if (drive.next == drive.videos.size()
            || (limitsApply && drive.maxAtOnce > 0 && drive.reading >= drive.maxAtOnce))
            continue;
        _turn = (_turn + tried + 1) % _drives.size();
        ++drive.reading;
        ++_taken;
        return drive.videos[drive.next++];
    }
    return {};
}

void ProcessingQueue::finished(const QString& video)
{
    const auto drive = _driveOfVideo.constFind(video);
    if (drive != _driveOfVideo.constEnd() && _drives[*drive].reading > 0)
        --_drives[*drive].reading;
}

QStringList ProcessingQueue::limitedDrives() const
{
    QStringList limited;
    for (const Drive& drive : _drives)
        if (drive.maxAtOnce > 0)
            limited.append(
                QStringLiteral("%1 (%2 at a time)").arg(QDir::toNativeSeparators(drive.root)).arg(drive.maxAtOnce));
    return limited;
}
