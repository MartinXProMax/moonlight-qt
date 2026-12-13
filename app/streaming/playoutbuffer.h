#pragma once

// CoView: an optional playout buffer for the watch-only viewer. COVIEW_BUFFER_MS (0-5000) holds
// video and audio back by that long, played out on the host's own timestamps rather than as
// packets happen to arrive, so network jitter shorter than the buffer no longer shows as stutter.
// 0 (or unset) leaves Moonlight's low-latency path exactly as it was.

#include <Limelight.h>

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace PlayoutBuffer {

// The configured delay in milliseconds, 0 when off. Read once from COVIEW_BUFFER_MS.
int delayMs();

// Maps a sender timestamp to local time: the smallest (arrival - timestamp) over the last few
// seconds is the fastest any packet got here, and a packet is due that long after its timestamp
// plus the delay. A sliding window rather than an all-time minimum follows clock drift between
// the two machines and route changes.
class ArrivalClock
{
public:
    // Records one arrival and returns the local time (us) when it is due.
    uint64_t due(uint64_t arrivalUs, uint64_t timestampUs, uint64_t delayUs);

private:
    static constexpr int kBuckets = 10;               // seconds of history
    static constexpr uint64_t kBucketUs = 1000000;
    static constexpr int64_t kJumpUs = 1500000;        // a jump in timestamps this big re-anchors

    int64_t m_Min[kBuckets];
    uint64_t m_BucketStartUs = 0;
    int m_Bucket = 0;
    bool m_Anchored = false;

    int64_t base() const;
    void reset(int64_t offset, uint64_t nowUs);
};

// Video: a thread takes every frame from moonlight-common-c as soon as it is assembled (so the
// library's own 15-frame queue never fills and flushes) and holds it, still compressed, until it
// is due. The decoder thread then asks this buffer instead of moonlight-common-c.
namespace Video {

// Starts the receiving thread; only after LiStartConnection() succeeded, and only when delayMs() > 0.
void start();
// Stops it and frees what is held; before LiStopConnection(), with the decoder already gone.
void stop();

// Drop-in replacements for LiWaitForNextVideoFrame() and friends. With the buffer off they call
// straight through.
bool waitForNextFrame(VIDEO_FRAME_HANDLE* handle, PDECODE_UNIT* du);
bool pollNextFrame(VIDEO_FRAME_HANDLE* handle, PDECODE_UNIT* du);
void completeFrame(VIDEO_FRAME_HANDLE handle, int drStatus);
void wakeWait();

// The decoder was recreated and needs an IDR frame: drop what is held up to the next one.
void flushUntilIdr();

}

// Audio: packets are queued as they arrive and a thread of its own decodes and plays each one
// when it is due, so a pause in arrivals is covered by what is held rather than heard.
class AudioDelayLine
{
public:
    // play is called on the delay line's thread with the packet (nullptr, 0 for a lost one).
    void start(int delayMs, uint64_t packetDurationUs, std::function<void(char*, int)> play);
    void stop();
    bool active() const { return m_Running; }
    void push(const char* data, int length);

private:
    struct Packet {
        uint64_t dueUs;
        std::vector<char> data;
        bool lost;
    };

    void run();

    std::function<void(char*, int)> m_Play;
    uint64_t m_DelayUs = 0;
    uint64_t m_PacketDurationUs = 0;
    uint64_t m_Count = 0;
    ArrivalClock m_Clock;

    std::mutex m_Lock;
    std::condition_variable m_Cond;
    std::deque<Packet> m_Queue;
    std::thread m_Thread;
    bool m_Running = false;
    bool m_Stopping = false;
};

}
