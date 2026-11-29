#include "hardwaredecoding.h"

#include <atomic>
#include <cstdarg>
#include <mutex>
#include <set>
#include <string>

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

// After this many videos in a row on which a thread's connection to the card failed (or declined a format the card
// decoded before), that thread makes itself a new connection.
constexpr int FAILURES_BEFORE_RECONNECTING = 2;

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

// Each processing thread has a connection of its own. Why: with one connection shared by all 16 threads of a scan,
// FFmpeg locks it around every use, so they queued on each other; and in long sessions the shared connection went
// wrong for all of them at once: the card declined formats it had decoded minutes before, then a scan froze with
// every thread waiting and nothing logged by the driver, each time cured only by restarting the program. A
// connection per thread isolates them: a connection that goes wrong only affects its thread, which replaces it.
struct ThreadDevice {
    ffmpeg::AVBufferRef* context = nullptr;
    ffmpeg::AVHWDeviceType type = ffmpeg::AV_HWDEVICE_TYPE_NONE;
    bool connected = false;
    int failuresInARow = 0;
    ~ThreadDevice() { ffmpeg::av_buffer_unref(&context); }
};
thread_local ThreadDevice threadDevice;

void logCallback(void* context, int level, const char* format, va_list arguments);

void installLogCallback()
{
    static std::once_flag once;
    std::call_once(once, [] { ffmpeg::av_log_set_callback(logCallback); });
}

// Whether this computer has a card to decode on, found once by opening and closing a connection.
struct Availability {
    bool available = false;
    ffmpeg::AVHWDeviceType type = ffmpeg::AV_HWDEVICE_TYPE_NONE;
};
const Availability& availability()
{
    static const Availability found = [] {
        installLogCallback();
        Availability result;
        ffmpeg::AVBufferRef* probe = connect(result.type);
        result.available = probe != nullptr;
        ffmpeg::av_buffer_unref(&probe);
        return result;
    }();
    return found;
}

// This thread's connection, made on first use; a reference of its own for the caller (null when there is no card).
ffmpeg::AVBufferRef* deviceReference(ffmpeg::AVHWDeviceType* type)
{
    installLogCallback();
    if (!threadDevice.connected) {
        threadDevice.context = connect(threadDevice.type);
        threadDevice.connected = true;
    }
    *type = threadDevice.type;
    return threadDevice.context != nullptr ? ffmpeg::av_buffer_ref(threadDevice.context) : nullptr;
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
    if (_held)
        --decodersOnCard();
}

Slot::Slot(Slot&& other) noexcept : _held(other._held)
{
    other._held = false;
}

Slot& Slot::operator=(Slot&& other) noexcept
{
    if (this != &other) {
        if (_held)
            --decodersOnCard();
        _held = other._held;
        other._held = false;
    }
    return *this;
}

Slot tryAcquire()
{
    Slot slot;
    if (!availability().available)
        return slot;
    int current = decodersOnCard().load();
    while (current < MAX_DECODERS_ON_CARD)
        if (decodersOnCard().compare_exchange_weak(current, current + 1)) {
            slot._held = true;
            break;
        }
    return slot;
}

bool attach(ffmpeg::AVCodecContext* context, const ffmpeg::AVCodec* codec, const Slot& slot)
{
    if (!slot || codec == nullptr)
        return false;
    ffmpeg::AVHWDeviceType type = ffmpeg::AV_HWDEVICE_TYPE_NONE;
    ffmpeg::AVBufferRef* device = deviceReference(&type);
    if (device == nullptr)
        return false;
    for (int index = 0;; ++index) {
        const ffmpeg::AVCodecHWConfig* config = ffmpeg::avcodec_get_hw_config(codec, index);
        if (config == nullptr) {
            ffmpeg::av_buffer_unref(&device);
            return false; // this codec has no decoder on the card
        }
        if ((config->methods & ffmpeg::AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) == 0 || config->device_type != type)
            continue;
        context->hw_device_ctx = device; // the decoder now owns this reference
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

void reportOutcome(bool decodedOnCard)
{
    if (decodedOnCard) {
        threadDevice.failuresInARow = 0;
        return;
    }
    if (++threadDevice.failuresInARow < FAILURES_BEFORE_RECONNECTING)
        return;
    // Decoders still using the old connection keep it alive until they close.
    ffmpeg::av_buffer_unref(&threadDevice.context);
    threadDevice.context = connect(threadDevice.type);
    threadDevice.failuresInARow = 0;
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
    const Availability& card = availability();
    if (!card.available)
        return QStringLiteral("processor only (no graphics card decoder available)");
    return QStringLiteral("graphics card (%1), a connection per thread, for up to %2 videos at once, processor for "
                          "the others (%3 in use now)")
        .arg(QString::fromLatin1(ffmpeg::av_hwdevice_get_type_name(card.type)))
        .arg(MAX_DECODERS_ON_CARD)
        .arg(decodersInUse());
}
} // namespace HardwareDecoding
