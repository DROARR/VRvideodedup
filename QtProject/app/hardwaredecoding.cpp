#include "hardwaredecoding.h"

#include <atomic>
#include <cstdarg>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace HardwareDecoding
{
namespace
{
// Measured on a VR library with an RTX 5090: a video read on the card took ~30 s against 60-115 s on the processor.
// Two decoders left the card ~20% busy, eight ~33%, while video memory use stayed at 12-15% of 32 GB: each decoder
// spends most of its time seeking and reading between keyframes, so many share the card's video engines well and
// keyframe-only decoding needs little memory. So every video of a typical scan (one per processor thread) may use
// the card; the limit only guards against very wide machines. On a card with little memory Windows pages surfaces to
// system memory, which slows those decoders but stays correct, and a card that refuses one falls back to the
// processor.
constexpr int MAX_DECODERS_ON_CARD = 32;

// Opens a connection to the card; null when there is no usable card.
ffmpeg::AVBufferRef* connect(ffmpeg::AVHWDeviceType& type)
{
#if defined(Q_OS_WIN)
    const char* const candidates[] = {"d3d11va"};
#elif defined(Q_OS_MACOS)
    const char* const candidates[] = {"videotoolbox"};
#else
    const char* const candidates[] = {"vaapi"};
#endif
    for (const char* name : candidates) {
        type = ffmpeg::av_hwdevice_find_type_by_name(name);
        if (type == ffmpeg::AV_HWDEVICE_TYPE_NONE)
            continue; // not built into this FFmpeg
        ffmpeg::AVBufferRef* context = nullptr;
        if (ffmpeg::av_hwdevice_ctx_create(&context, type, nullptr, nullptr, 0) >= 0)
            return context;
    }
    type = ffmpeg::AV_HWDEVICE_TYPE_NONE;
    return nullptr;
}

void logCallback(void* context, int level, const char* format, va_list arguments);

// Connections to the card, each lent to one decoder at a time (with its Slot) and returned when it closes. Why:
// with one connection shared by all 16 threads of a scan, FFmpeg locked it around every use, and in long sessions it
// went wrong for all of them at once: the card declined formats it had decoded minutes before, then a scan froze
// with every thread waiting and nothing logged by the driver, each time cured only by restarting the program. A
// connection per decoder isolates them, and one that failed is closed instead of returned.
// Not a connection per thread: those were closed as threads ended, which on Windows happens under the system's
// lock for loading and unloading, where releasing a graphics device can deadlock with the driver; the test program
// hung on exit. So connections are only closed from ordinary code, and the pool is deliberately never destroyed:
// the process's exit frees them.
struct Pool {
    std::mutex mutex;
    std::vector<ffmpeg::AVBufferRef*> idle;
    ffmpeg::AVHWDeviceType type = ffmpeg::AV_HWDEVICE_TYPE_NONE;
    bool probed = false;
    bool available = false;
};

Pool& pool()
{
    static Pool* const created = new Pool; // never deleted, see above
    return *created;
}

// Whether this computer has a card to decode on: the first connection, made once, is kept for the first decoder.
bool cardAvailable()
{
    Pool& connections = pool();
    std::lock_guard lock(connections.mutex);
    if (!connections.probed) {
        connections.probed = true;
        ffmpeg::av_log_set_callback(logCallback);
        if (ffmpeg::AVBufferRef* first = connect(connections.type)) {
            connections.idle.push_back(first);
            connections.available = true;
        }
    }
    return connections.available;
}

// A connection for one decoder: an idle one, or a new one. Null if none could be made.
ffmpeg::AVBufferRef* lendConnection()
{
    Pool& connections = pool();
    {
        std::lock_guard lock(connections.mutex);
        if (!connections.idle.empty()) {
            ffmpeg::AVBufferRef* connection = connections.idle.back();
            connections.idle.pop_back();
            return connection;
        }
    }
    ffmpeg::AVHWDeviceType type = ffmpeg::AV_HWDEVICE_TYPE_NONE;
    return connect(type);
}

void returnConnection(ffmpeg::AVBufferRef* connection, bool broken)
{
    if (broken) {
        ffmpeg::av_buffer_unref(&connection); // FFmpeg frees it once no decoder or frame uses it
        return;
    }
    Pool& connections = pool();
    std::lock_guard lock(connections.mutex);
    connections.idle.push_back(connection);
}

// FFmpeg's own words for why the card refused or failed, per thread (decoding here runs on the calling thread). The
// app keeps FFmpeg's log quiet, so this is the only place they surface: the first error, or else the first warning.
thread_local std::string cardMessage;
thread_local int cardMessageLevel = AV_LOG_QUIET;

void logCallback(void* context, int level, const char* format, va_list arguments)
{
    if (level <= AV_LOG_WARNING && (cardMessage.empty() || (level <= AV_LOG_ERROR && cardMessageLevel > AV_LOG_ERROR)))
    {
        va_list copy;
        va_copy(copy, arguments);
        char line[512];
        int prefix = 1;
        ffmpeg::av_log_format_line(context, level, format, copy, line, sizeof(line), &prefix);
        va_end(copy);
        cardMessage = line;
        while (!cardMessage.empty() && (cardMessage.back() == '\n' || cardMessage.back() == '\r'))
            cardMessage.pop_back();
        cardMessageLevel = level;
    }
    ffmpeg::av_log_default_callback(context, level, format, arguments);
}

std::mutex& formatsMutex()
{
    static std::mutex mutex;
    return mutex;
}

std::set<QString>& formatsDecodedOnCard()
{
    static std::set<QString> formats;
    return formats;
}

std::atomic<int>& decodersOnCard()
{
    static std::atomic<int> count{0};
    return count;
}

// The card's pixel format for each decoder, chosen in attach() and handed to FFmpeg's format callback.
ffmpeg::AVPixelFormat chooseFormat(ffmpeg::AVCodecContext* context, const ffmpeg::AVPixelFormat* offered)
{
    const auto wanted = static_cast<ffmpeg::AVPixelFormat>(reinterpret_cast<intptr_t>(context->opaque));
    for (const ffmpeg::AVPixelFormat* format = offered; *format != ffmpeg::AV_PIX_FMT_NONE; ++format)
        if (*format == wanted)
            return *format;
    // The card cannot decode this stream after all (profile, size): take the first processor format instead.
    for (const ffmpeg::AVPixelFormat* format = offered; *format != ffmpeg::AV_PIX_FMT_NONE; ++format) {
        const ffmpeg::AVPixFmtDescriptor* descriptor = ffmpeg::av_pix_fmt_desc_get(*format);
        if (descriptor != nullptr && (descriptor->flags & AV_PIX_FMT_FLAG_HWACCEL) == 0)
            return *format;
    }
    return ffmpeg::AV_PIX_FMT_NONE;
}
} // namespace

Slot::~Slot()
{
    release();
}

void Slot::release()
{
    if (_connection != nullptr)
        returnConnection(_connection, _broken);
    if (_held)
        --decodersOnCard();
    _connection = nullptr;
    _held = false;
    _broken = false;
}

Slot::Slot(Slot&& other) noexcept
    : _held(other._held), _broken(other._broken), _noConnection(other._noConnection), _connection(other._connection)
{
    other._held = false;
    other._broken = false;
    other._connection = nullptr;
}

Slot& Slot::operator=(Slot&& other) noexcept
{
    if (this != &other) {
        release();
        _held = other._held;
        _broken = other._broken;
        _connection = other._connection;
        _noConnection = other._noConnection;
        other._held = false;
        other._broken = false;
        other._connection = nullptr;
    }
    return *this;
}

Slot tryAcquire()
{
    Slot slot;
    if (!cardAvailable())
        return slot;
    int current = decodersOnCard().load();
    while (current < MAX_DECODERS_ON_CARD)
        if (decodersOnCard().compare_exchange_weak(current, current + 1)) {
            slot._held = true;
            break;
        }
    if (slot._held) {
        slot._connection = lendConnection();
        if (slot._connection == nullptr) {
            slot.release();
            slot._noConnection = true;
        }
    }
    return slot;
}

bool attach(ffmpeg::AVCodecContext* context, const ffmpeg::AVCodec* codec, const Slot& slot)
{
    if (!slot || codec == nullptr)
        return false;
    const ffmpeg::AVHWDeviceType type = pool().type;
    for (int index = 0;; ++index) {
        const ffmpeg::AVCodecHWConfig* config = ffmpeg::avcodec_get_hw_config(codec, index);
        if (config == nullptr)
            return false; // this codec has no decoder on the card
        if ((config->methods & ffmpeg::AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) == 0 || config->device_type != type)
            continue;
        context->hw_device_ctx = ffmpeg::av_buffer_ref(slot._connection);
        if (context->hw_device_ctx == nullptr)
            return false;
        context->opaque = reinterpret_cast<void*>(static_cast<intptr_t>(config->pix_fmt));
        context->get_format = chooseFormat;
        // The card does the decoding; processor threads would only add frame-threading on top of the hardware
        // decoder, which FFmpeg supports least well.
        context->thread_count = 1;
        return true;
    }
}

const ffmpeg::AVFrame* toSystemMemory(const ffmpeg::AVFrame* frame, ffmpeg::AVFrame* copy)
{
    if (frame->hw_frames_ctx == nullptr)
        return frame;
    // The copy's memory is reused while pictures keep their size: allocating ~45 MB afresh for each 8K keyframe made
    // the system zero that much memory hundreds of times per video.
    if (copy->buf[0] != nullptr && (copy->width != frame->width || copy->height != frame->height))
        ffmpeg::av_frame_unref(copy);
    if (ffmpeg::av_hwframe_transfer_data(copy, frame, 0) < 0)
        return nullptr;
    copy->width = frame->width;
    copy->height = frame->height;
    return copy;
}

void clearCardMessage()
{
    cardMessage.clear();
    cardMessageLevel = AV_LOG_QUIET;
}

QString takeCardMessage()
{
    const QString message = QString::fromStdString(cardMessage).trimmed();
    clearCardMessage();
    return message;
}

void noteDecodedOnCard(const QString& format)
{
    std::lock_guard lock(formatsMutex());
    formatsDecodedOnCard().insert(format);
}

bool decodedOnCardBefore(const QString& format)
{
    std::lock_guard lock(formatsMutex());
    return formatsDecodedOnCard().count(format) > 0;
}

int idleConnections()
{
    Pool& connections = pool();
    std::lock_guard lock(connections.mutex);
    return static_cast<int>(connections.idle.size());
}

int decodersInUse()
{
    return decodersOnCard().load();
}

int maxDecodersOnCard()
{
    return MAX_DECODERS_ON_CARD;
}

QString description()
{
    if (!cardAvailable())
        return QStringLiteral("processor only (no graphics card decoder available)");
    return QStringLiteral("graphics card (%1), a connection per video, for up to %2 videos at once, processor for "
                          "the others (%3 in use now)")
        .arg(QString::fromLatin1(ffmpeg::av_hwdevice_get_type_name(pool().type)))
        .arg(MAX_DECODERS_ON_CARD)
        .arg(decodersInUse());
}
} // namespace HardwareDecoding
