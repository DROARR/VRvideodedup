#ifndef HARDWAREDECODING_H
#define HARDWAREDECODING_H

#include <QString>

#include "ffmpeg.h"

// Decoding on the graphics card for picture timelines and their frame by frame checks.
//
// Why: matching cut copies by picture decodes hundreds of 8K keyframes per video, and on a VR library that kept the
// processor at 85-90% while the graphics card's video decoder, built for exactly this, sat idle. FFmpeg's Windows
// build already includes D3D11VA (VideoToolbox on macOS), so no new dependency is needed.
//
// Each processing thread decodes over a connection of its own (see ThreadDevice in the .cpp), and a limited number
// of decoders run on the card at once; videos that find no free place decode on the processor meanwhile. Anything
// the card cannot do (a codec, a size, a failure mid-file) falls back to the processor, which always works.
namespace HardwareDecoding
{
// A place on the card for one decoder, with a connection to the card of its own, released when this goes out of
// scope. Empty when none is free or the card cannot decode at all.
class Slot
{
  public:
    Slot() = default;
    ~Slot();
    Slot(Slot&& other) noexcept;
    Slot& operator=(Slot&& other) noexcept;
    Slot(const Slot&) = delete;
    Slot& operator=(const Slot&) = delete;
    explicit operator bool() const { return _held; }
    // The card failed on this slot's connection: it is closed rather than lent again.
    void markBroken() { _broken = true; }
    // Empty because a new connection to the card could not be made, not because no place was free.
    bool noConnection() const { return _noConnection; }

  private:
    friend Slot tryAcquire();
    friend bool attach(ffmpeg::AVCodecContext*, const ffmpeg::AVCodec*, const Slot&);
    void release();
    bool _held = false;
    bool _broken = false;
    bool _noConnection = false;
    ffmpeg::AVBufferRef* _connection = nullptr; // lent from the pool for as long as the slot is held
};
Slot tryAcquire();

// Sets the decoder up to decode on the card, before avcodec_open2. False when this codec cannot: decode on the
// processor then. The slot must outlive the decoder.
bool attach(ffmpeg::AVCodecContext* context, const ffmpeg::AVCodec* codec, const Slot& slot);

// A frame decoded on the card copied to memory the scaler can read; the frame itself when it already is there.
// Null if the copy failed. `copy` and its memory are reused between calls.
const ffmpeg::AVFrame* toSystemMemory(const ffmpeg::AVFrame* frame, ffmpeg::AVFrame* copy);

// For the log: what decodes keyframes, e.g. "graphics card (d3d11va)" or "processor only".
QString description();

// FFmpeg's first error (or warning) on this thread since the last clear, which says why the card refused or failed.
void clearCardMessage();
QString takeCardMessage();

// Picture formats the card decoded this session: a format it later declines means the card ran short of something,
// not that it cannot decode it.
void noteDecodedOnCard(const QString& format);
bool decodedOnCardBefore(const QString& format);
int decodersInUse();
int idleConnections();
int maxDecodersOnCard();
} // namespace HardwareDecoding

#endif // HARDWAREDECODING_H
