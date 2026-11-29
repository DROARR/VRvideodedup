#ifdef _WIN32
// Windows' headers before FFmpeg's, which include them inside a namespace too. NOMINMAX: windows.h otherwise defines
// min and max as macros, which breaks std::max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <d3d11.h>
#endif

#include "cardshrinker.h"

#ifdef _WIN32

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace ffmpeg
{
extern "C" {
#include "libavutil/hwcontext_d3d11va.h"
}
} // namespace ffmpeg

namespace
{
thread_local std::string failure;

std::string describe(HRESULT result)
{
    const char* name = "";
    switch (static_cast<unsigned long>(result)) {
    case 0x887A0001UL:
        name = " invalid call";
        break;
    case 0x887A0005UL:
        name = " device removed";
        break;
    case 0x887A0006UL:
        name = " device hung";
        break;
    case 0x887A0007UL:
        name = " device reset";
        break;
    case 0x887A0020UL:
        name = " driver internal error";
        break;
    case 0x8007000EUL:
        name = " out of memory";
        break;
    default:
        break;
    }
    char text[64];
    std::snprintf(text, sizeof(text), "%08lx%s", static_cast<unsigned long>(result), name);
    return text;
}

std::string removedReasonOf(ID3D11Device* device)
{
    const HRESULT reason = device != nullptr ? device->GetDeviceRemovedReason() : S_OK;
    return reason == S_OK ? std::string() : describe(reason);
}

template <typename T> void release(T*& object)
{
    if (object != nullptr)
        object->Release();
    object = nullptr;
}

// The connection's immediate context is shared by every decoder on it, and FFmpeg uses it from its own calls:
// FFmpeg's lock keeps them from using it at the same time.
class DeviceLock
{
  public:
    explicit DeviceLock(ffmpeg::AVD3D11VADeviceContext* device) : _device(device) { _device->lock(_device->lock_ctx); }
    ~DeviceLock() { _device->unlock(_device->lock_ctx); }
    DeviceLock(const DeviceLock&) = delete;
    DeviceLock& operator=(const DeviceLock&) = delete;

  private:
    ffmpeg::AVD3D11VADeviceContext* _device;
};
} // namespace

struct CardShrinker::State {
    ffmpeg::AVBufferRef* deviceRef = nullptr; // keeps the device alive as long as the objects made on it
    ffmpeg::AVD3D11VADeviceContext* device = nullptr;
    ID3D11VideoProcessorEnumerator* enumerator = nullptr;
    ID3D11VideoProcessor* processor = nullptr;
    ID3D11Texture2D* output = nullptr;
    ID3D11Texture2D* staging = nullptr;
    ID3D11VideoProcessorOutputView* outputView = nullptr;
    struct InputView {
        ID3D11Texture2D* texture = nullptr;
        UINT slice = 0;
        ID3D11VideoProcessorInputView* view = nullptr;
    };
    std::vector<InputView> inputViews; // one per surface of the decoder's pool, made once each
    int inputWidth = 0;
    int inputHeight = 0;
    ffmpeg::AVFrame* shrunk = nullptr;

    ~State()
    {
        for (InputView& input : inputViews)
            release(input.view);
        release(outputView);
        release(staging);
        release(output);
        release(processor);
        release(enumerator);
        ffmpeg::av_frame_free(&shrunk);
        ffmpeg::av_buffer_unref(&deviceRef);
    }

    bool setUp(const ffmpeg::AVFrame* frame, ID3D11Texture2D* texture)
    {
        const auto* frames = reinterpret_cast<const ffmpeg::AVHWFramesContext*>(frame->hw_frames_ctx->data);
        deviceRef = ffmpeg::av_buffer_ref(frames->device_ref);
        if (deviceRef == nullptr)
            return false;
        device = static_cast<ffmpeg::AVD3D11VADeviceContext*>(frames->device_ctx->hwctx);
        if (device->video_device == nullptr || device->video_context == nullptr)
            return false;
        inputWidth = frame->width;
        inputHeight = frame->height;
        const double scale = static_cast<double>(SHRUNK_EDGE) / (std::max)(inputWidth, inputHeight);
        // NV12 needs even sizes.
        const UINT width = (std::max)(2, static_cast<int>(inputWidth * scale + 1) & ~1);
        const UINT height = (std::max)(2, static_cast<int>(inputHeight * scale + 1) & ~1);

        D3D11_VIDEO_PROCESSOR_CONTENT_DESC content{};
        content.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        content.InputFrameRate = {30, 1};
        content.InputWidth = static_cast<UINT>(inputWidth);
        content.InputHeight = static_cast<UINT>(inputHeight);
        content.OutputFrameRate = {30, 1};
        content.OutputWidth = width;
        content.OutputHeight = height;
        content.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;
        if (FAILED(device->video_device->CreateVideoProcessorEnumerator(&content, &enumerator)))
            return false;

        D3D11_TEXTURE2D_DESC decoded{};
        texture->GetDesc(&decoded);
        UINT support = 0;
        if (FAILED(enumerator->CheckVideoProcessorFormat(decoded.Format, &support))
            || (support & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT) == 0)
            return false;
        support = 0;
        if (FAILED(enumerator->CheckVideoProcessorFormat(DXGI_FORMAT_NV12, &support))
            || (support & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT) == 0)
            return false;
        if (FAILED(device->video_device->CreateVideoProcessor(enumerator, 0, &processor)))
            return false;

        D3D11_TEXTURE2D_DESC target{};
        target.Width = width;
        target.Height = height;
        target.MipLevels = 1;
        target.ArraySize = 1;
        target.Format = DXGI_FORMAT_NV12;
        target.SampleDesc.Count = 1;
        target.Usage = D3D11_USAGE_DEFAULT;
        target.BindFlags = D3D11_BIND_RENDER_TARGET;
        if (FAILED(device->device->CreateTexture2D(&target, nullptr, &output)))
            return false;
        D3D11_TEXTURE2D_DESC readable = target;
        readable.Usage = D3D11_USAGE_STAGING;
        readable.BindFlags = 0;
        readable.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(device->device->CreateTexture2D(&readable, nullptr, &staging)))
            return false;
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC outputDesc{};
        outputDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        if (FAILED(device->video_device->CreateVideoProcessorOutputView(output, enumerator, &outputDesc, &outputView)))
            return false;

        DeviceLock lock(device);
        ID3D11VideoContext* video = device->video_context;
        // Only scale: the same colour space in and out, no automatic enhancement, the decoded picture without the
        // padding its surface may have.
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE colours{};
        colours.YCbCr_Matrix = 1; // BT.709
        colours.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
        video->VideoProcessorSetStreamColorSpace(processor, 0, &colours);
        video->VideoProcessorSetOutputColorSpace(processor, &colours);
        video->VideoProcessorSetStreamFrameFormat(processor, 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
        video->VideoProcessorSetStreamAutoProcessingMode(processor, 0, FALSE);
        const RECT source{0, 0, inputWidth, inputHeight};
        video->VideoProcessorSetStreamSourceRect(processor, 0, TRUE, &source);
        const RECT destination{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
        video->VideoProcessorSetStreamDestRect(processor, 0, TRUE, &destination);
        video->VideoProcessorSetOutputTargetRect(processor, TRUE, &destination);

        shrunk = ffmpeg::av_frame_alloc();
        if (shrunk == nullptr)
            return false;
        shrunk->format = ffmpeg::AV_PIX_FMT_NV12;
        shrunk->width = static_cast<int>(width);
        shrunk->height = static_cast<int>(height);
        return ffmpeg::av_frame_get_buffer(shrunk, 0) >= 0;
    }

    ID3D11VideoProcessorInputView* inputView(ID3D11Texture2D* texture, UINT slice)
    {
        for (const InputView& input : inputViews)
            if (input.texture == texture && input.slice == slice)
                return input.view;
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC desc{};
        desc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        desc.Texture2D.ArraySlice = slice;
        ID3D11VideoProcessorInputView* view = nullptr;
        if (FAILED(device->video_device->CreateVideoProcessorInputView(texture, enumerator, &desc, &view)))
            return nullptr;
        inputViews.push_back({texture, slice, view});
        return view;
    }

    bool shrink(ID3D11Texture2D* texture, UINT slice)
    {
        ID3D11VideoProcessorInputView* input = inputView(texture, slice);
        if (input == nullptr)
            return false;
        DeviceLock lock(device);
        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE;
        stream.pInputSurface = input;
        if (FAILED(device->video_context->VideoProcessorBlt(processor, outputView, 0, 1, &stream)))
            return false;
        device->device_context->CopyResource(staging, output);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(device->device_context->Map(staging, 0, D3D11_MAP_READ, 0, &mapped)))
            return false;
        // An NV12 texture keeps its interleaved colour plane right after the brightness rows, at the same pitch.
        const auto* rows = static_cast<const uint8_t*>(mapped.pData);
        const size_t width = static_cast<size_t>(shrunk->width);
        for (int y = 0; y < shrunk->height; ++y)
            std::memcpy(shrunk->data[0] + y * shrunk->linesize[0], rows + y * mapped.RowPitch, width);
        const uint8_t* colours = rows + static_cast<size_t>(mapped.RowPitch) * shrunk->height;
        for (int y = 0; y < shrunk->height / 2; ++y)
            std::memcpy(shrunk->data[1] + y * shrunk->linesize[1], colours + y * mapped.RowPitch, width);
        device->device_context->Unmap(staging, 0);
        return true;
    }
};

CardShrinker::CardShrinker() = default;
CardShrinker::~CardShrinker() = default;

const ffmpeg::AVFrame* CardShrinker::shrink(const ffmpeg::AVFrame* frame)
{
    // VSDC_SHRINK_ON_CARD=0 copies whole pictures back instead: a switch for telling whether shrinking on the card is
    // what makes Windows remove card connections in long scans.
    static const bool off = [] {
        const char* setting = std::getenv("VSDC_SHRINK_ON_CARD");
        return setting != nullptr && std::strcmp(setting, "0") == 0;
    }();
    if (off || _broken || frame->format != ffmpeg::AV_PIX_FMT_D3D11 || frame->hw_frames_ctx == nullptr
        || (std::max)(frame->width, frame->height) <= SHRINK_ABOVE_EDGE)
        return nullptr;
    // FFmpeg's D3D11 frames: the surface pool's texture array, and which of its slices holds this picture.
    auto* texture = reinterpret_cast<ID3D11Texture2D*>(frame->data[0]);
    const UINT slice = static_cast<UINT>(reinterpret_cast<intptr_t>(frame->data[1]));
    if (_state && (_state->inputWidth != frame->width || _state->inputHeight != frame->height))
        _state.reset(); // the picture size changed mid-stream
    auto fail = [&](const char* step) -> const ffmpeg::AVFrame* {
        failure = std::string("shrinking on the card failed at ") + step;
        if (_state && _state->device != nullptr) {
            const std::string removed = removedReasonOf(_state->device->device);
            if (!removed.empty())
                failure += ", device removed: " + removed;
        }
        _state.reset();
        _broken = true;
        return nullptr;
    };
    if (!_state) {
        _state = std::make_unique<State>();
        if (!_state->setUp(frame, texture))
            return fail("setting up");
    }
    if (!_state->shrink(texture, slice))
        return fail("shrinking");
    failure.clear();
    return _state->shrunk;
}

std::string CardShrinker::removedReason(const ffmpeg::AVBufferRef* hwDeviceContext)
{
    if (hwDeviceContext == nullptr)
        return {};
    const auto* device = reinterpret_cast<const ffmpeg::AVHWDeviceContext*>(hwDeviceContext->data);
    if (device->type != ffmpeg::AV_HWDEVICE_TYPE_D3D11VA)
        return {};
    return removedReasonOf(static_cast<const ffmpeg::AVD3D11VADeviceContext*>(device->hwctx)->device);
}

std::string CardShrinker::lastFailure()
{
    return failure;
}

#else

struct CardShrinker::State {
};

std::string CardShrinker::removedReason(const ffmpeg::AVBufferRef*)
{
    return {};
}

std::string CardShrinker::lastFailure()
{
    return {};
}

CardShrinker::CardShrinker() = default;
CardShrinker::~CardShrinker() = default;

const ffmpeg::AVFrame* CardShrinker::shrink(const ffmpeg::AVFrame*)
{
    return nullptr;
}

#endif
