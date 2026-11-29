#include "visualtimeline.h"

#include "audiofingerprint.h"
#include "cardshrinker.h"
#include "ffmpeg.h"
#include "ffmpegfileinput.h"
#include "hardwaredecoding.h"
#include "scancontrol.h"
#include "visualfingerprint.h"

#include <QElapsedTimer>
#include <QImage>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <map>
#include <set>

namespace VisualTimeline
{
namespace
{
constexpr int64_t MIN_SAMPLE_INTERVAL_MS = 1000; // at most one keyframe per second: enough to locate any clip
// A large 8K keyframe is ~3 MB, so a long video's timeline is capped: 360 keyframes still place a clip of a 30 minute
// video to within ~5 s, which the frame by frame check refines, while reading hundreds of MB instead of gigabytes.
constexpr int64_t MAX_SAMPLES_PER_VIDEO = 360;
constexpr size_t MAX_SAMPLES = 4 * 3600; // ~4 hours of one sample per second
constexpr int SAMPLE_EDGE = 64;          // pHash only uses a 32x32 picture
constexpr int MAX_SKIPPED_CORRUPT_PACKETS = 500;
constexpr int MAX_RANGE_FRAMES = 3000; // decodeRange safety net, ~100 s at 30 fps
constexpr size_t MIN_INDEXED_KEYFRAMES = 3;
constexpr int64_t JUMP_AIM_PAST_MS = 300;
constexpr int MAX_PACKETS_AFTER_JUMP = 8; // a jump lands on the keyframe, possibly behind a few other packets

constexpr int MIN_MATCHED_SAMPLES = 3;
constexpr int64_t MIN_WINDOW_MS = 2000;
constexpr int64_t MAX_WINDOW_MS = 8000;
constexpr int64_t MAX_SAMPLE_COVER_MS = 5000; // per side

constexpr int BANDS = 4; // a close pair (<= CLOSE_BITS apart) usually agrees exactly on at least one 16-bit band
constexpr size_t MAX_BAND_GROUP = 200;
// A picture found in more videos than this is no evidence that two of them share footage: studio intros and logos,
// and sets a studio films many videos in, recur across hundreds of a library's videos. A scan of ~11,000 VR videos
// gave 14,702 candidate pairs, each confirmed by decoding stretches of both videos, which would have taken days.
// The cost: a video with more copies than this in one scan has its copies found only through pictures they do not
// share with the rest, which a real copy still has plenty of.
constexpr int MAX_VIDEOS_SHARING_A_PICTURE = 16;
constexpr int64_t CANDIDATE_BUCKET_MS = 2000;
constexpr int MIN_CANDIDATE_VOTES = 3;
// A clip keyframe looking this many bits closer to its moment of the longer video than to any other is distinctive.
constexpr int MIN_DISTINCTIVE_MARGIN_BITS = 3;

struct Decoder {
    ffmpeg::AVCodecContext* context = nullptr;
    int stream = -1;
    ffmpeg::AVRational timeBase{0, 1};
    int64_t start = 0;
    bool onCard = false;
    ffmpeg::AVFrame* copy = nullptr;        // a frame decoded on the card, copied back for the scaler
    std::unique_ptr<CardShrinker> shrinker; // shrinks frames on the card before copying them back, when it can
    QString cardNote;                       // why a decoder meant for the card is not on it, for the log
    ~Decoder()
    {
        shrinker.reset(); // its views onto the decoder's surfaces go before the decoder
        ffmpeg::av_frame_free(&copy);
        ffmpeg::avcodec_free_context(&context); // before the slot is released, which frees the card's surfaces
    }
    HardwareDecoding::Slot slot; // released after the destructor body has freed the decoder using it
};

QString openDecoder(ffmpeg::AVFormatContext* format, bool keyframesOnly, Decoding decoding, Decoder& decoder)
{
    decoder.stream = findVideoStream(format);
    if (decoder.stream < 0)
        return QStringLiteral("no video stream");
    const ffmpeg::AVStream* stream = format->streams[decoder.stream];
    decoder.timeBase = stream->time_base;
    decoder.start = stream->start_time != AV_NOPTS_VALUE ? stream->start_time : 0;
    for (unsigned int index = 0; index < format->nb_streams; ++index)
        if (static_cast<int>(index) != decoder.stream)
            format->streams[index]->discard = ffmpeg::AVDISCARD_ALL;

    const ffmpeg::AVCodec* codec = ffmpeg::avcodec_find_decoder(stream->codecpar->codec_id);
    decoder.context = codec ? ffmpeg::avcodec_alloc_context3(codec) : nullptr;
    if (decoder.context == nullptr || ffmpeg::avcodec_parameters_to_context(decoder.context, stream->codecpar) < 0)
        return QStringLiteral("no decoder for its picture");
    if (keyframesOnly) {
        decoder.context->skip_frame = ffmpeg::AVDISCARD_NONKEY;
        // A scan already processes one video per core: one decoding thread each avoids oversubscribing them.
        decoder.context->thread_count = 1;
    }
    else {
        // Frame by frame checks run one pair per core too. FFmpeg's default of a thread per core for each decoder
        // ran 16 checks x 16 threads, each thread holding its own 8K frames: the processor at 100% and ~30 GB of
        // memory for a scan's final matching.
        decoder.context->thread_count = 2;
    }
    if (decoding == Decoding::cardWhenFree) {
        decoder.slot = HardwareDecoding::tryAcquire();
        decoder.onCard = HardwareDecoding::attach(decoder.context, codec, decoder.slot);
        if (!decoder.onCard) {
            if (decoder.slot.noConnection())
                decoder.cardNote = QStringLiteral("no new connection to the graphics card could be made [FFmpeg: %1]")
                                       .arg(HardwareDecoding::takeCardMessage());
            else if (!decoder.slot)
                decoder.cardNote = QStringLiteral("no free place on the graphics card (%1 of %2 in use, %3 idle "
                                                  "connections)")
                                       .arg(HardwareDecoding::decodersInUse())
                                       .arg(HardwareDecoding::maxDecodersOnCard())
                                       .arg(HardwareDecoding::idleConnections());
            else
                decoder.cardNote = QStringLiteral("the graphics card has no decoder for this format");
            decoder.slot = {}; // free the slot for a video the card can decode
        }
        else {
            decoder.copy = ffmpeg::av_frame_alloc();
            decoder.shrinker = std::make_unique<CardShrinker>();
        }
    }
    if (ffmpeg::avcodec_open2(decoder.context, codec, nullptr) < 0)
        return QStringLiteral("could not open the decoder for its picture");
    return {};
}

// The decoded frame where the scaler can read it: shrunk on the card and copied back if decoded there, or copied back
// whole when the card cannot shrink it. Null if copying failed.
const ffmpeg::AVFrame* readableFrame(const ffmpeg::AVFrame* frame, const Decoder& decoder)
{
    if (decoder.copy == nullptr)
        return frame;
    if (const ffmpeg::AVFrame* shrunk = decoder.shrinker->shrink(frame))
        return shrunk;
    return HardwareDecoding::toSystemMemory(frame, decoder.copy);
}

int64_t streamMs(int64_t timestamp, const Decoder& decoder)
{
    return (timestamp - decoder.start) * 1000 * decoder.timeBase.num / decoder.timeBase.den;
}

int64_t frameTimestamp(const ffmpeg::AVFrame* frame)
{
    if (frame->best_effort_timestamp != AV_NOPTS_VALUE)
        return frame->best_effort_timestamp;
    return frame->pts;
}

// Scales the decoded frame straight down to a tiny picture, so 8K frames never exist as full-size RGB images, then
// fingerprints it the way matching fingerprints every capture.
std::optional<uint64_t> framePhash(const ffmpeg::AVFrame* frame, ffmpeg::SwsContext*& scaler)
{
    if (frame->width <= 0 || frame->height <= 0)
        return std::nullopt;
    const double scale = static_cast<double>(SAMPLE_EDGE) / std::max(frame->width, frame->height);
    const int width = std::max(1, static_cast<int>(std::lround(frame->width * scale)));
    const int height = std::max(1, static_cast<int>(std::lround(frame->height * scale)));
    // Area averaging rather than bicubic: shrinking an 8K picture to 64 pixels cost ~16 ms bicubic against ~6 ms by
    // area, ~340 times per video, once the decoding moved to the graphics card and left the processor the bottleneck.
    // The two give fingerprints within a bit or two of each other (far under CLOSE_BITS), so timelines cached before
    // the change still match new ones.
    scaler = ffmpeg::sws_getCachedContext(scaler, frame->width, frame->height,
                                          static_cast<ffmpeg::AVPixelFormat>(frame->format), width, height,
                                          ffmpeg::AV_PIX_FMT_RGB24, SWS_AREA, nullptr, nullptr, nullptr);
    if (scaler == nullptr)
        return std::nullopt;
    QImage picture(width, height, QImage::Format_RGB888);
    uint8_t* destination[1] = {picture.bits()};
    const int destinationStride[1] = {static_cast<int>(picture.bytesPerLine())};
    ffmpeg::sws_scale(scaler, frame->data, frame->linesize, 0, frame->height, destination, destinationStride);

    const FrameAnalysis analysis = VisualFingerprintBuilder::analyzeFrame(picture);
    if (!analysis.informative)
        return std::nullopt; // black or flat frames look alike in every video
    const auto crop = VisualFingerprintBuilder::unanimousBlackBarCrop({analysis});
    const QImage tile = VisualFingerprintBuilder::transformTile(picture, crop, FingerprintRotation::none);
    return VisualFingerprintBuilder::build(tile, true).phash;
}

// Adds the time `work` takes to `total`, for the per-stage times in the log.
template <typename Work> auto timed(int64_t& totalNs, Work&& work)
{
    QElapsedTimer timer;
    timer.start();
    struct Add {
        int64_t& total;
        QElapsedTimer& timer;
        ~Add() { total += timer.nsecsElapsed(); }
    } add{totalNs, timer};
    return work();
}

int similarity(uint64_t a, uint64_t b)
{
    return 64 - std::popcount(a ^ b);
}

int64_t medianSpacingMs(const std::vector<Sample>& samples)
{
    if (samples.size() < 2)
        return MIN_SAMPLE_INTERVAL_MS;
    std::vector<int64_t> spacings;
    for (size_t i = 1; i < samples.size(); ++i)
        spacings.push_back(static_cast<int64_t>(samples[i].timeMs) - samples[i - 1].timeMs);
    std::nth_element(spacings.begin(), spacings.begin() + static_cast<std::ptrdiff_t>(spacings.size() / 2),
                     spacings.end());
    return spacings[spacings.size() / 2];
}
} // namespace

namespace
{
// `triedCard`: the decoder was set up on the card, whether or not any picture came off it.
ExtractionResult extractOnce(const QString& filePathName, Decoding decoding, bool& triedCard)
{
    ExtractionResult result;
    triedCard = false;
    FfmpegFileInput input(filePathName, FfmpegFileInput::JUMPING_BUFFER_BYTES);
    if (input.context() == nullptr) {
        result.error = QStringLiteral("%1 to read its picture timeline").arg(input.error());
        return result;
    }
    Decoder decoder;
    // On any return: a connection the card failed on (or declined a format on that it decoded before) is closed
    // rather than lent to another video. Destroyed before the decoder, while its slot is still held.
    struct CloseConnectionIfFailed {
        Decoder& decoder;
        ExtractionResult& result;
        ~CloseConnectionIfFailed()
        {
            if (!decoder.onCard || result.decodedOnCard)
                return;
            const bool failed = !result.error.isEmpty() || result.samples.empty();
            if (failed || HardwareDecoding::decodedOnCardBefore(result.pictureFormat))
                decoder.slot.markBroken();
        }
    } closeConnectionIfFailed{decoder, result};
    HardwareDecoding::clearCardMessage();
    result.error = openDecoder(input.context(), true, decoding, decoder);
    triedCard = decoder.onCard; // also when opening failed on the card, so that the processor tries it again
    result.cardNote = decoder.cardNote;
    if (!result.error.isEmpty())
        return result;
    {
        const ffmpeg::AVCodecParameters* picture = input.context()->streams[decoder.stream]->codecpar;
        const char* profile = ffmpeg::avcodec_profile_name(picture->codec_id, picture->profile);
        result.pictureFormat = QStringLiteral("%1%2 %3x%4")
                                   .arg(QString::fromLatin1(ffmpeg::avcodec_get_name(picture->codec_id)),
                                        profile ? QStringLiteral(" ") + QString::fromLatin1(profile) : QString())
                                   .arg(picture->width)
                                   .arg(picture->height);
    }

    ffmpeg::AVPacket* packet = ffmpeg::av_packet_alloc();
    ffmpeg::AVFrame* frame = ffmpeg::av_frame_alloc();
    ffmpeg::SwsContext* scaler = nullptr;
    int64_t lastSentMs = INT64_MIN;
    int skippedCorruptPackets = 0;
    int failedCopiesFromCard = 0;

    ExtractionResult::Times& times = result.times;
    auto receiveFrames = [&]() {
        while (timed(times.decodingNs, [&] { return ffmpeg::avcodec_receive_frame(decoder.context, frame); }) >= 0) {
            const int64_t timestamp = frameTimestamp(frame);
            if (timestamp != AV_NOPTS_VALUE) {
                const int64_t ms = streamMs(timestamp, decoder);
                result.decodedOnCard = result.decodedOnCard || frame->hw_frames_ctx != nullptr;
                const ffmpeg::AVFrame* readable = timed(times.copyingNs, [&] { return readableFrame(frame, decoder); });
                const std::optional<uint64_t> phash =
                    readable ? timed(times.fingerprintingNs, [&] { return framePhash(readable, scaler); })
                             : std::nullopt;
                if (readable == nullptr)
                    ++failedCopiesFromCard;
                if (phash && ms >= 0 && ms <= UINT32_MAX && result.samples.size() < MAX_SAMPLES)
                    result.samples.push_back({static_cast<uint32_t>(ms), *phash});
            }
            ffmpeg::av_frame_unref(frame);
        }
    };

    // Most containers index their keyframes (MP4 lists every one). Jumping straight to the wanted keyframes reads only
    // those, a fraction of the file, where reading packets in order reads all of it: with several large VR files
    // processed at once from one external drive, reading whole files twice (sound, then keyframes) made scans take
    // hours while the processor waited on the drive.
    const int64_t durationMs = input.context()->duration > 0 ? input.context()->duration / 1000 : 0;
    const int64_t sampleIntervalMs = std::max(MIN_SAMPLE_INTERVAL_MS, durationMs / MAX_SAMPLES_PER_VIDEO);
    std::vector<int64_t> wanted;
    {
        ffmpeg::AVStream* stream = input.context()->streams[decoder.stream];
        int64_t lastWantedMs = INT64_MIN;
        const int entries = ffmpeg::avformat_index_get_entries_count(stream);
        for (int i = 0; i < entries; ++i) {
            const ffmpeg::AVIndexEntry* entry = ffmpeg::avformat_index_get_entry(stream, i);
            if (entry == nullptr || (entry->flags & AVINDEX_KEYFRAME) == 0)
                continue;
            const int64_t ms = streamMs(entry->timestamp, decoder);
            if (lastWantedMs == INT64_MIN || ms - lastWantedMs >= sampleIntervalMs) {
                wanted.push_back(entry->timestamp);
                lastWantedMs = ms;
            }
        }
    }
    // An index this short is not worth trusting (a few cue points, a broken index): read in order instead.
    const bool jumpToKeyframes = wanted.size() >= MIN_INDEXED_KEYFRAMES;
    for (size_t next = 0; jumpToKeyframes && next < wanted.size() && result.samples.size() < MAX_SAMPLES; ++next) {
        if (ScanControl::stopRequested()) {
            result.error = QStringLiteral("stopped by the user"); // an error, so a partial timeline is never cached
            break;
        }
        // Index times are decoding times, which run a little ahead of presentation times when frames are reordered;
        // seeking "at or before" exactly there can land on the previous keyframe. Aiming a bit past it, well under the
        // one second between wanted keyframes, lands on the one wanted.
        const int64_t aim = wanted[next] + JUMP_AIM_PAST_MS * decoder.timeBase.den / (1000LL * decoder.timeBase.num);
        if (timed(times.readingNs,
                  [&] { return ffmpeg::av_seek_frame(input.context(), decoder.stream, aim, AVSEEK_FLAG_BACKWARD); })
            < 0)
            continue;
        for (int attempt = 0; attempt < MAX_PACKETS_AFTER_JUMP; ++attempt) {
            if (timed(times.readingNs, [&] { return ffmpeg::av_read_frame(input.context(), packet); }) < 0)
                break;
            const bool keyframe = packet->stream_index == decoder.stream && (packet->flags & AV_PKT_FLAG_KEY) != 0;
            if (keyframe
                && timed(times.decodingNs, [&] { return ffmpeg::avcodec_send_packet(decoder.context, packet); }) < 0
                && ++skippedCorruptPackets > MAX_SKIPPED_CORRUPT_PACKETS)
                result.error = QStringLiteral("too many corrupt picture packets");
            ffmpeg::av_packet_unref(packet);
            if (keyframe) {
                // Decoders hold frames back to reorder them; after a jump that would pair a picture with another
                // keyframe's time. Draining makes this keyframe come out now, with its own time, and flushing
                // readies the decoder for the next jump.
                timed(times.decodingNs, [&] { return ffmpeg::avcodec_send_packet(decoder.context, nullptr); });
                receiveFrames();
                ffmpeg::avcodec_flush_buffers(decoder.context);
                break;
            }
        }
        if (!result.error.isEmpty())
            break;
    }

    while (!jumpToKeyframes && result.samples.size() < MAX_SAMPLES) {
        if (ScanControl::stopRequested()) {
            result.error = QStringLiteral("stopped by the user");
            break;
        }
        const int read = timed(times.readingNs, [&] { return ffmpeg::av_read_frame(input.context(), packet); });
        if (read == AVERROR_EOF)
            break;
        if (read < 0) {
            result.error = QStringLiteral("stopped reading its picture early");
            break;
        }
        // Only keyframes are sent at all: they decode on their own, and skipping the rest unread by the decoder is
        // what makes a timeline of an 8K video affordable.
        if (packet->stream_index == decoder.stream && (packet->flags & AV_PKT_FLAG_KEY) != 0) {
            const int64_t timestamp = packet->pts != AV_NOPTS_VALUE ? packet->pts : packet->dts;
            const int64_t ms = timestamp != AV_NOPTS_VALUE ? streamMs(timestamp, decoder) : lastSentMs;
            if (timestamp == AV_NOPTS_VALUE || lastSentMs == INT64_MIN || ms - lastSentMs >= sampleIntervalMs) {
                lastSentMs = ms;
                if (timed(times.decodingNs, [&] { return ffmpeg::avcodec_send_packet(decoder.context, packet); }) < 0
                    && ++skippedCorruptPackets > MAX_SKIPPED_CORRUPT_PACKETS)
                {
                    result.error = QStringLiteral("too many corrupt picture packets");
                    ffmpeg::av_packet_unref(packet);
                    break;
                }
                receiveFrames();
            }
        }
        ffmpeg::av_packet_unref(packet);
    }
    ffmpeg::avcodec_send_packet(decoder.context, nullptr);
    receiveFrames();

    std::sort(result.samples.begin(), result.samples.end(),
              [](const Sample& l, const Sample& r) { return l.timeMs < r.timeMs; });
    // A jump can still land on a keyframe already sampled: keep each moment once.
    result.samples.erase(std::unique(result.samples.begin(), result.samples.end(),
                                     [](const Sample& l, const Sample& r) { return l.timeMs == r.timeMs; }),
                         result.samples.end());
    if (failedCopiesFromCard > 0 && result.error.isEmpty())
        result.error =
            QStringLiteral("could not copy %1 pictures back from the graphics card").arg(failedCopiesFromCard);
    // What went wrong on the card, for the log: Windows removing the connection, or shrinking giving up.
    if (decoder.onCard) {
        QStringList trouble;
        const std::string removed = CardShrinker::removedReason(decoder.context->hw_device_ctx);
        if (!removed.empty())
            trouble.append(QStringLiteral("connection removed by Windows: %1").arg(QString::fromStdString(removed)));
        if (decoder.shrinker && decoder.shrinker->broken())
            trouble.append(QString::fromStdString(CardShrinker::lastFailure()));
        result.cardTrouble = trouble.join(QStringLiteral("; "));
    }
    ffmpeg::sws_freeContext(scaler);
    ffmpeg::av_frame_free(&frame);
    ffmpeg::av_packet_free(&packet);
    return result;
}
} // namespace

ExtractionResult extract(const QString& filePathName, Decoding decoding)
{
    bool triedCard = false;
    ExtractionResult result = extractOnce(filePathName, decoding, triedCard);
    const QString ffmpegSays = HardwareDecoding::takeCardMessage();
    const bool cardFailed = triedCard && (!result.error.isEmpty() || result.samples.empty());
    // The card declining a format it decoded earlier this session is a failure of that video's connection, which
    // extractOnce() then closed. Declining a format it never decoded (8K H.264 on NVIDIA cards) is just what the card
    // can do, and FFmpeg then decodes on the processor.
    const bool declinedKnownFormat = triedCard && !cardFailed && !result.decodedOnCard
                                     && HardwareDecoding::decodedOnCardBefore(result.pictureFormat);
    if (result.decodedOnCard)
        HardwareDecoding::noteDecodedOnCard(result.pictureFormat);
    const QString cardTrouble = result.cardTrouble;
    QString cardNote = result.cardNote;
    if (triedCard && !result.decodedOnCard) {
        cardNote = cardFailed ? QStringLiteral("the graphics card failed: %1")
                                    .arg(result.error.isEmpty() ? QStringLiteral("no pictures") : result.error)
                   : declinedKnownFormat ? QStringLiteral("the graphics card declined a format it decoded earlier")
                                         : QStringLiteral("the graphics card declined this format");
        if (!ffmpegSays.isEmpty())
            cardNote += QStringLiteral(" [FFmpeg: %1]").arg(ffmpegSays);
    }
    // The processor decodes anything FFmpeg can; the card may not (an unusual profile, a size beyond its limit, a
    // driver problem), and then reports errors or yields no pictures. Redoing such a video on the processor keeps
    // the card a pure speed-up: it never loses a timeline the processor would have found.
    const bool stopped = ScanControl::stopRequested();
    if (cardFailed && !stopped)
        result = extractOnce(filePathName, Decoding::processorOnly, triedCard);
    result.cardNote = cardNote;
    result.cardTrouble = cardTrouble;
    return result;
}

namespace
{
std::vector<Sample> decodeRangeOnce(const QString& filePathName, int64_t fromMs, int64_t toMs, Decoding decoding,
                                    bool& decodedOnCard)
{
    std::vector<Sample> samples;
    decodedOnCard = false;
    FfmpegFileInput input(filePathName);
    if (input.context() == nullptr)
        return samples;
    Decoder decoder;
    // A connection the card gave no frames on is closed rather than lent to another video.
    struct CloseConnectionIfFailed {
        Decoder& decoder;
        const std::vector<Sample>& samples;
        ~CloseConnectionIfFailed()
        {
            if (decoder.onCard && samples.empty())
                decoder.slot.markBroken();
        }
    } closeConnectionIfFailed{decoder, samples};
    const QString opened = openDecoder(input.context(), false, decoding, decoder);
    decodedOnCard = decoder.onCard; // also when opening failed on the card, so that the processor tries it again
    if (!opened.isEmpty())
        return samples;

    const int64_t target =
        decoder.start + std::max<int64_t>(0, fromMs) * decoder.timeBase.den / (1000LL * decoder.timeBase.num);
    if (ffmpeg::av_seek_frame(input.context(), decoder.stream, target, AVSEEK_FLAG_BACKWARD) < 0
        && ffmpeg::avformat_seek_file(input.context(), decoder.stream, INT64_MIN, target, target, 0) < 0)
        return samples;

    ffmpeg::AVPacket* packet = ffmpeg::av_packet_alloc();
    ffmpeg::AVFrame* frame = ffmpeg::av_frame_alloc();
    ffmpeg::SwsContext* scaler = nullptr;
    int decoded = 0;
    bool done = false;
    auto receiveFrames = [&]() {
        while (!done && ffmpeg::avcodec_receive_frame(decoder.context, frame) >= 0) {
            const int64_t timestamp = frameTimestamp(frame);
            if (timestamp != AV_NOPTS_VALUE) {
                const int64_t ms = streamMs(timestamp, decoder);
                if (ms > toMs)
                    done = true;
                else if (ms >= fromMs)
                    if (const ffmpeg::AVFrame* readable = readableFrame(frame, decoder))
                        if (const std::optional<uint64_t> phash = framePhash(readable, scaler))
                            samples.push_back({static_cast<uint32_t>(std::max<int64_t>(ms, 0)), *phash});
            }
            ffmpeg::av_frame_unref(frame);
            done = done || ++decoded > MAX_RANGE_FRAMES;
        }
    };
    while (!done && !ScanControl::stopRequested()) {
        if (ffmpeg::av_read_frame(input.context(), packet) < 0)
            break;
        if (packet->stream_index == decoder.stream) {
            ffmpeg::avcodec_send_packet(decoder.context, packet);
            receiveFrames();
        }
        ffmpeg::av_packet_unref(packet);
    }
    if (!done) {
        ffmpeg::avcodec_send_packet(decoder.context, nullptr);
        receiveFrames();
    }
    ffmpeg::sws_freeContext(scaler);
    ffmpeg::av_frame_free(&frame);
    ffmpeg::av_packet_free(&packet);
    return samples;
}
} // namespace

std::vector<Sample> decodeRange(const QString& filePathName, int64_t fromMs, int64_t toMs, Decoding decoding)
{
    bool decodedOnCard = false;
    std::vector<Sample> samples = decodeRangeOnce(filePathName, fromMs, toMs, decoding, decodedOnCard);
    if (samples.empty() && decodedOnCard && !ScanControl::stopRequested())
        samples = decodeRangeOnce(filePathName, fromMs, toMs, Decoding::processorOnly, decodedOnCard);
    return samples;
}

Alignment align(const std::vector<Sample>& a, const std::vector<Sample>& b, int64_t aDurationMs, int64_t bDurationMs)
{
    Alignment result;
    struct Match {
        int64_t offset; // a time - b time
        uint32_t bTime;
        int similarity;
    };
    std::vector<Match> matches;
    for (const Sample& bSample : b)
        for (const Sample& aSample : a) {
            const int alike = similarity(aSample.phash, bSample.phash);
            if (alike >= 64 - CLOSE_BITS)
                matches.push_back({static_cast<int64_t>(aSample.timeMs) - bSample.timeMs, bSample.timeMs, alike});
        }
    if (matches.empty())
        return result;
    std::sort(matches.begin(), matches.end(), [](const Match& l, const Match& r) { return l.offset < r.offset; });

    // Two copies' keyframes fall on different moments, so one offset shows up spread over about a keyframe spacing
    // of each video: matches are grouped in windows that wide.
    const int64_t spacing = (medianSpacingMs(a) + medianSpacingMs(b)) / 2;
    const int64_t window = std::clamp<int64_t>(spacing * 3 / 2, MIN_WINDOW_MS, MAX_WINDOW_MS);
    result.toleranceMs = std::clamp<int64_t>(spacing, MIN_WINDOW_MS / 2, MAX_WINDOW_MS / 2);

    // Each b sample stands for the stretch of b up to halfway to its neighbouring samples (keyframes can be several
    // seconds apart), capped so a long gap with no keyframe is not claimed as shared.
    const int64_t bSpacing = medianSpacingMs(b);
    std::vector<std::pair<int64_t, int64_t>> bCover(b.size());
    for (size_t i = 0; i < b.size(); ++i) {
        const int64_t before = i > 0 ? static_cast<int64_t>(b[i].timeMs) - b[i - 1].timeMs : bSpacing;
        const int64_t after = i + 1 < b.size() ? static_cast<int64_t>(b[i + 1].timeMs) - b[i].timeMs : bSpacing;
        bCover[i] = {std::min(before / 2, MAX_SAMPLE_COVER_MS), std::min(after / 2, MAX_SAMPLE_COVER_MS)};
    }
    auto coverOf = [&](uint32_t time) {
        const auto found = std::lower_bound(b.begin(), b.end(), time,
                                            [](const Sample& sample, uint32_t t) { return sample.timeMs < t; });
        return bCover[static_cast<size_t>(found - b.begin())];
    };

    std::vector<std::pair<int64_t, int64_t>> coveredIntervals;
    std::vector<std::pair<uint32_t, int>> supporting; // b time and bits apart of each sample supporting the offset
    int64_t strongestFrom = 0;
    int64_t strongestTo = 0;
    size_t strongest = 0;
    size_t end = 0;
    for (size_t start = 0; start < matches.size(); ++start) {
        end = std::max(end, start);
        while (end < matches.size() && matches[end].offset - matches[start].offset <= window)
            ++end;
        std::set<uint32_t> distinctB;
        for (size_t m = start; m < end; ++m)
            distinctB.insert(matches[m].bTime);
        if (static_cast<int>(distinctB.size()) < MIN_MATCHED_SAMPLES)
            continue;
        for (const uint32_t time : distinctB)
            coveredIntervals.push_back(
                {static_cast<int64_t>(time) - coverOf(time).first, static_cast<int64_t>(time) + coverOf(time).second});
        if (distinctB.size() > strongest) {
            strongest = distinctB.size();
            // The best looking match of each b sample estimates the offset; their median resists stray matches.
            std::vector<std::pair<uint32_t, const Match*>> best;
            for (size_t m = start; m < end; ++m) {
                auto found = std::find_if(best.begin(), best.end(),
                                          [&](const auto& entry) { return entry.first == matches[m].bTime; });
                if (found == best.end())
                    best.push_back({matches[m].bTime, &matches[m]});
                else if (matches[m].similarity > found->second->similarity)
                    found->second = &matches[m];
            }
            std::vector<int64_t> offsets;
            std::vector<int> bitsApart;
            result.matchedSampleTimesMs.clear();
            supporting.clear();
            strongestFrom = matches[start].offset;
            strongestTo = matches[end - 1].offset;
            for (const auto& [time, match] : best) {
                offsets.push_back(match->offset);
                bitsApart.push_back(64 - match->similarity);
                supporting.push_back({time, 64 - match->similarity});
                result.matchedSampleTimesMs.push_back(time);
            }
            std::nth_element(bitsApart.begin(), bitsApart.begin() + static_cast<std::ptrdiff_t>(bitsApart.size() / 2),
                             bitsApart.end());
            result.medianBitsApart = bitsApart[bitsApart.size() / 2];
            std::sort(result.matchedSampleTimesMs.begin(), result.matchedSampleTimesMs.end());
            std::nth_element(offsets.begin(), offsets.begin() + static_cast<std::ptrdiff_t>(offsets.size() / 2),
                             offsets.end());
            result.offsetMs = offsets[offsets.size() / 2];
        }
    }
    if (strongest == 0)
        return result;
    {
        std::set<uint32_t> lookingAlike;
        for (const Match& match : matches)
            lookingAlike.insert(match.bTime);
        result.samplesLookingAlike = static_cast<int>(lookingAlike.size());
        // Each supporting sample's closest look elsewhere in a, well away from the offset.
        std::map<uint32_t, int> closestElsewhere;
        for (const Match& match : matches)
            if (match.offset < strongestFrom - window || match.offset > strongestTo + window) {
                auto [entry, added] = closestElsewhere.try_emplace(match.bTime, 64 - match.similarity);
                if (!added)
                    entry->second = std::min(entry->second, 64 - match.similarity);
            }
        for (const auto& [time, bits] : supporting) {
            const auto elsewhere = closestElsewhere.find(time);
            if (elsewhere == closestElsewhere.end() || elsewhere->second - bits >= MIN_DISTINCTIVE_MARGIN_BITS)
                ++result.distinctiveSamples;
        }
    }

    auto coveredBy = [bDurationMs](std::vector<std::pair<int64_t, int64_t>> intervals) {
        std::sort(intervals.begin(), intervals.end());
        int64_t covered = 0;
        int64_t reach = INT64_MIN;
        for (auto [from, to] : intervals) {
            from = std::max<int64_t>(from, 0);
            to = std::min(to, bDurationMs);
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
    };
    const int64_t shorter = std::min(aDurationMs, bDurationMs);
    const bool longEnough = shorter >= AudioFingerprint::MIN_DURATION_MS;
    result.overlapMs = std::min(coveredBy(coveredIntervals), shorter);
    result.aligned = longEnough && result.overlapMs >= AudioFingerprint::requiredOverlapMs(shorter);
    std::vector<std::pair<int64_t, int64_t>> offsetIntervals;
    for (const auto& [time, bits] : supporting)
        offsetIntervals.push_back(
            {static_cast<int64_t>(time) - coverOf(time).first, static_cast<int64_t>(time) + coverOf(time).second});
    result.offsetOverlapMs = std::min(coveredBy(offsetIntervals), shorter);
    result.offsetAloneAligned = longEnough && result.offsetOverlapMs >= AudioFingerprint::requiredOverlapMs(shorter);
    return result;
}

std::vector<std::pair<int, int>> candidatePairs(const std::vector<const std::vector<Sample>*>& samplesPerVideo)
{
    // Works through one video at a time, against the videos after it. Why: collecting every close pair of samples
    // first held all of them in memory at once, which grows with the square of a library's look-alike footage: a scan
    // of ~11,000 VR videos (~3.7 million samples, many from the same studios and sets) ran a PC out of memory.
    // Video by video, memory is bounded by one video's close pairs: every pair is found once, from its first video.
    struct Entry {
        uint16_t band;
        int video;
        uint32_t index;
        bool operator<(const Entry& o) const
        {
            return std::tie(band, video, index) < std::tie(o.band, o.video, o.index);
        }
    };
    std::array<std::vector<Entry>, BANDS> entriesPerBand;
    for (int band = 0; band < BANDS; ++band) {
        std::vector<Entry>& entries = entriesPerBand[band];
        for (int video = 0; video < static_cast<int>(samplesPerVideo.size()); ++video)
            for (uint32_t index = 0; index < samplesPerVideo[video]->size(); ++index)
                entries.push_back(
                    {static_cast<uint16_t>((*samplesPerVideo[video])[index].phash >> (16 * band)), video, index});
        std::sort(entries.begin(), entries.end());
    }

    struct ClosePair {
        int videoB;
        uint32_t indexA;
        uint32_t indexB;
        bool operator<(const ClosePair& o) const
        {
            return std::tie(videoB, indexA, indexB) < std::tie(o.videoB, o.indexA, o.indexB);
        }
        bool operator==(const ClosePair& o) const
        {
            return videoB == o.videoB && indexA == o.indexA && indexB == o.indexB;
        }
    };
    struct Vote {
        int videoB;
        int64_t bucket;
        bool operator<(const Vote& o) const { return std::tie(videoB, bucket) < std::tie(o.videoB, o.bucket); }
    };
    std::vector<std::pair<int, int>> result;
    std::vector<ClosePair> close;
    std::vector<ClosePair> closeToSample;
    std::vector<Vote> votes;
    for (int videoA = 0; videoA < static_cast<int>(samplesPerVideo.size()); ++videoA) {
        if (ScanControl::stopRequested())
            break;
        const std::vector<Sample>& samplesA = *samplesPerVideo[videoA];
        close.clear();
        for (uint32_t indexA = 0; indexA < samplesA.size(); ++indexA) {
            // Every sample of another video close to this one, earlier videos included, to tell a picture many videos
            // share; only pairs with later videos are kept, each pair being found from its first video.
            closeToSample.clear();
            for (int band = 0; band < BANDS; ++band) {
                const std::vector<Entry>& entries = entriesPerBand[band];
                const uint16_t value = static_cast<uint16_t>(samplesA[indexA].phash >> (16 * band));
                const auto group = std::equal_range(entries.begin(), entries.end(), Entry{value, 0, 0},
                                                    [](const Entry& l, const Entry& r) { return l.band < r.band; });
                // A band value shared by very many samples is a dark or flat picture: no evidence of a copy.
                if (static_cast<size_t>(group.second - group.first) > MAX_BAND_GROUP)
                    continue;
                for (auto entry = group.first; entry != group.second; ++entry)
                    if (entry->video != videoA
                        && similarity(samplesA[indexA].phash, (*samplesPerVideo[entry->video])[entry->index].phash)
                               >= 64 - CLOSE_BITS)
                        closeToSample.push_back({entry->video, indexA, entry->index});
            }
            std::sort(closeToSample.begin(), closeToSample.end());
            int videosSharing = 0;
            for (size_t i = 0; i < closeToSample.size(); ++i)
                if (i == 0 || closeToSample[i].videoB != closeToSample[i - 1].videoB)
                    ++videosSharing;
            if (videosSharing > MAX_VIDEOS_SHARING_A_PICTURE)
                continue;
            for (const ClosePair& pair : closeToSample)
                if (pair.videoB > videoA)
                    close.push_back(pair);
        }
        std::sort(close.begin(), close.end());
        close.erase(std::unique(close.begin(), close.end()), close.end()); // a pair agreeing on two bands votes once

        votes.clear();
        for (const ClosePair& pair : close) {
            const int64_t offset = static_cast<int64_t>(samplesA[pair.indexA].timeMs)
                                   - (*samplesPerVideo[pair.videoB])[pair.indexB].timeMs;
            votes.push_back(
                {pair.videoB, static_cast<int64_t>(std::floor(static_cast<double>(offset) / CANDIDATE_BUCKET_MS))});
        }
        std::sort(votes.begin(), votes.end());

        for (size_t start = 0; start < votes.size();) {
            size_t end = start;
            while (end < votes.size() && !(votes[start] < votes[end]))
                ++end;
            // Offsets spread over a keyframe spacing, so a bucket also counts its next neighbour's votes.
            size_t next = end;
            while (next < votes.size() && votes[next].videoB == votes[start].videoB
                   && votes[next].bucket == votes[start].bucket + 1)
                ++next;
            if (static_cast<int>(next - start) >= MIN_CANDIDATE_VOTES) {
                const auto pair = std::make_pair(videoA, votes[start].videoB);
                if (result.empty() || result.back() != pair)
                    result.push_back(pair);
            }
            start = end;
        }
    }
    return result;
}
} // namespace VisualTimeline
