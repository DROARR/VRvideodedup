#include "hardwaredecoding.h"

#include <atomic>
#include <mutex>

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

struct Device {
    ffmpeg::AVBufferRef* context = nullptr;
    ffmpeg::AVHWDeviceType type = ffmpeg::AV_HWDEVICE_TYPE_NONE;
};

const Device& device()
{
    static Device created;
    static std::once_flag once;
    std::call_once(once, [] {
#if defined(Q_OS_WIN)
        const char* const candidates[] = {"d3d11va"};
#elif defined(Q_OS_MACOS)
        const char* const candidates[] = {"videotoolbox"};
#else
        const char* const candidates[] = {"vaapi"};
#endif
        for (const char* name : candidates) {
            const ffmpeg::AVHWDeviceType type = ffmpeg::av_hwdevice_find_type_by_name(name);
            if (type == ffmpeg::AV_HWDEVICE_TYPE_NONE)
                continue; // not built into this FFmpeg
            ffmpeg::AVBufferRef* context = nullptr;
            if (ffmpeg::av_hwdevice_ctx_create(&context, type, nullptr, nullptr, 0) >= 0) {
                created.context = context; // one device shared by every decoder; FFmpeg locks it between threads
                created.type = type;
                break;
            }
        }
    });
    return created;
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
    if (device().context == nullptr)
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
    const Device& card = device();
    for (int index = 0;; ++index) {
        const ffmpeg::AVCodecHWConfig* config = ffmpeg::avcodec_get_hw_config(codec, index);
        if (config == nullptr)
            return false; // this codec has no decoder on the card
        if ((config->methods & ffmpeg::AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) == 0
            || config->device_type != card.type)
            continue;
        context->hw_device_ctx = ffmpeg::av_buffer_ref(card.context);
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

QString description()
{
    const Device& card = device();
    if (card.context == nullptr)
        return QStringLiteral("processor only (no graphics card decoder available)");
    return QStringLiteral("graphics card (%1) for up to %2 videos at once, processor for the others")
        .arg(QString::fromLatin1(ffmpeg::av_hwdevice_get_type_name(card.type)))
        .arg(MAX_DECODERS_ON_CARD);
}
} // namespace HardwareDecoding
