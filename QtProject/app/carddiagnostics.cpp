#ifdef _WIN32
// Windows' headers before FFmpeg's, which include them inside a namespace too. NOMINMAX: windows.h otherwise defines
// min and max as macros.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <d3d11.h>
#endif

#include "carddiagnostics.h"

#ifdef _WIN32

namespace ffmpeg
{
extern "C" {
#include "libavutil/hwcontext_d3d11va.h"
}
} // namespace ffmpeg

std::string removedCardConnectionReason(const ffmpeg::AVBufferRef* hwDeviceContext)
{
    if (hwDeviceContext == nullptr)
        return {};
    const auto* device = reinterpret_cast<const ffmpeg::AVHWDeviceContext*>(hwDeviceContext->data);
    if (device->type != ffmpeg::AV_HWDEVICE_TYPE_D3D11VA)
        return {};
    ID3D11Device* d3d = static_cast<const ffmpeg::AVD3D11VADeviceContext*>(device->hwctx)->device;
    const HRESULT reason = d3d != nullptr ? d3d->GetDeviceRemovedReason() : S_OK;
    if (reason == S_OK)
        return {};
    const char* name = "";
    switch (static_cast<unsigned long>(reason)) {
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
    std::snprintf(text, sizeof(text), "%08lx%s", static_cast<unsigned long>(reason), name);
    return text;
}

#else

std::string removedCardConnectionReason(const ffmpeg::AVBufferRef*)
{
    return {};
}

#endif
