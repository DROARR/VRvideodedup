#ifndef CARDDIAGNOSTICS_H
#define CARDDIAGNOSTICS_H

// Standard headers before ffmpeg.h: it includes FFmpeg's C headers inside a namespace, so the C library headers they
// pull in must already be included outside it.
#include <cerrno>
#include <cinttypes>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "ffmpeg.h"

// Why Windows removed the card connection behind `hwDeviceContext` (an FFmpeg hardware device), for the log, e.g.
// "887a0007 device reset"; empty when it was not removed, or not on Windows.
// Why: in long scans the card started refusing videos with "Could not create the texture (887a0005)", device
// removed, with nothing in Windows' event log; the reason Windows gives (here "device reset": a badly formed command)
// is what showed shrinking pictures on the card with its video processor to be the cause.
std::string removedCardConnectionReason(const ffmpeg::AVBufferRef* hwDeviceContext);

#endif // CARDDIAGNOSTICS_H
