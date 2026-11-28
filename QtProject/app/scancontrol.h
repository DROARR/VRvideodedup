#ifndef SCANCONTROL_H
#define SCANCONTROL_H

#include <atomic>

// Lets the user's Stop reach work that runs for minutes inside a single video: reading the sound or the keyframes
// of a large VR file. Without it Stop waited for every video in progress to finish, then still ran the offset copy
// search, so the app looked stuck on "Stopping...".
namespace ScanControl
{
inline std::atomic<bool>& stopFlag()
{
    static std::atomic<bool> flag{false};
    return flag;
}
inline bool stopRequested()
{
    return stopFlag().load(std::memory_order_relaxed);
}
inline void requestStop(bool stop)
{
    stopFlag().store(stop, std::memory_order_relaxed);
}
} // namespace ScanControl

#endif // SCANCONTROL_H
