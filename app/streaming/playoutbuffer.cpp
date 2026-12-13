#include "playoutbuffer.h"

#include <SDL.h>

#include <QtGlobal>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>

namespace PlayoutBuffer {

// moonlight-common-c's own status for "free this frame, it was never decoded" (DR_CLEANUP in
// VideoDepacketizer.c): neither requests an IDR frame nor marks one as processed.
static constexpr int kDrCleanup = -1000;

// Most frames held at once: 5 s at 240 fps with room to spare. Past it the oldest is due now.
static constexpr size_t kMaxVideoFrames = 2048;

// Most audio packets held at once: 5 s of 5 ms packets with room to spare.
static constexpr size_t kMaxAudioPackets = 4096;

// An audio packet this late is dropped rather than played, so audio catches up after a stall
// or when the sound card runs slower than the sharer's clock, instead of drifting later.
static constexpr uint64_t kAudioLateUs = 80000;

int delayMs()
{
    static const int ms = [] {
        bool ok = false;
        int v = qEnvironmentVariableIntValue("COVIEW_BUFFER_MS", &ok);
        return ok ? qBound(0, v, 5000) : 0;
    }();
    return ms;
}

static uint64_t delayUs()
{
    return (uint64_t)delayMs() * 1000;
}

// ArrivalClock

int64_t ArrivalClock::base() const
{
    return *std::min_element(m_Min, m_Min + kBuckets);
}

void ArrivalClock::reset(int64_t offset, uint64_t nowUs)
{
    std::fill(m_Min, m_Min + kBuckets, INT64_MAX);
    m_Bucket = 0;
    m_Min[0] = offset;
    m_BucketStartUs = nowUs;
    m_Anchored = true;
}

uint64_t ArrivalClock::due(uint64_t arrivalUs, uint64_t timestampUs, uint64_t delayUs)
{
    int64_t offset = (int64_t)arrivalUs - (int64_t)timestampUs;

    if (!m_Anchored) {
        reset(offset, arrivalUs);
    }
    else {
        int64_t b = base();
        // The sender's timestamps jumped (its encoder restarted, say): start over from here
        // rather than playing everything at once or holding it far too long.
        if (offset < b - kJumpUs || offset > b + (int64_t)delayUs + kJumpUs) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "CoView playout buffer: timestamps jumped by %lld ms, re-anchoring",
                        (long long)((offset - b) / 1000));
            reset(offset, arrivalUs);
        }
    }

    // Move the window on by whole seconds (arrivals can be out of order by a little)
    for (int i = 0; i < kBuckets && arrivalUs >= m_BucketStartUs + kBucketUs; i++) {
        m_Bucket = (m_Bucket + 1) % kBuckets;
        m_Min[m_Bucket] = INT64_MAX;
        m_BucketStartUs += kBucketUs;
    }
    if (arrivalUs >= m_BucketStartUs + kBucketUs) {
        m_BucketStartUs = arrivalUs;
    }

    m_Min[m_Bucket] = std::min(m_Min[m_Bucket], offset);

    // base() <= offset, so this is never later than arrival + delay
    return (uint64_t)((int64_t)timestampUs + base()) + delayUs;
}

// Video

namespace Video {

namespace {

struct Held {
    VIDEO_FRAME_HANDLE handle;
    PDECODE_UNIT du;
    uint64_t dueUs;
};

std::mutex s_Lock;
std::condition_variable s_Cond;
std::deque<Held> s_Queue;
std::thread s_Thread;
std::atomic<bool> s_Stopping { false };
bool s_Running = false;
bool s_WakePending = false;
bool s_DropUntilIdr = false;
ArrivalClock s_Clock;

void freeAll(std::deque<Held>& frames)
{
    for (const Held& h : frames) {
        LiCompleteVideoFrame(h.handle, kDrCleanup);
    }
    frames.clear();
}

void receive()
{
    const uint64_t delay = delayUs();

    while (!s_Stopping) {
        VIDEO_FRAME_HANDLE handle;
        PDECODE_UNIT du;
        if (!LiWaitForNextVideoFrame(&handle, &du)) {
            // Woken to stop, or the connection is going down and the queue says so at once
            if (!s_Stopping) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            continue;
        }

        uint64_t arrival = du->enqueueTimeUs != 0 ? du->enqueueTimeUs : LiGetMicroseconds();

        std::unique_lock<std::mutex> lock(s_Lock);
        if (s_DropUntilIdr) {
            if (du->frameType != FRAME_TYPE_IDR) {
                lock.unlock();
                LiCompleteVideoFrame(handle, kDrCleanup);
                continue;
            }
            s_DropUntilIdr = false;
        }

        uint64_t due = du->presentationTimeUs != 0
                ? s_Clock.due(arrival, du->presentationTimeUs, delay)
                : arrival + delay;
        s_Queue.push_back({ handle, du, due });
        if (s_Queue.size() > kMaxVideoFrames) {
            s_Queue.front().dueUs = 0;
        }
        lock.unlock();
        s_Cond.notify_all();
    }
}

bool popDue(PDECODE_UNIT* du, VIDEO_FRAME_HANDLE* handle, uint64_t nowUs)
{
    if (s_Queue.empty() || s_Queue.front().dueUs > nowUs) {
        return false;
    }
    *handle = s_Queue.front().handle;
    *du = s_Queue.front().du;
    s_Queue.pop_front();

    // Shift the frame's receive times past the time it was held, so the stats count decode
    // time as decode time rather than as decode time plus the buffer.
    if ((*du)->enqueueTimeUs != 0 && nowUs > (*du)->enqueueTimeUs) {
        uint64_t held = nowUs - (*du)->enqueueTimeUs;
        (*du)->enqueueTimeUs += held;
        (*du)->receiveTimeUs += held;
    }
    return true;
}

}

void start()
{
    if (delayMs() <= 0 || s_Running) {
        return;
    }
    s_Stopping = false;
    s_WakePending = false;
    s_DropUntilIdr = false;
    s_Clock = ArrivalClock();
    s_Thread = std::thread(receive);
    s_Running = true;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "CoView playout buffer: video held back %d ms", delayMs());
}

void stop()
{
    if (!s_Running) {
        return;
    }
    s_Stopping = true;
    LiWakeWaitForVideoFrame();
    s_Cond.notify_all();
    s_Thread.join();
    s_Running = false;

    std::deque<Held> left;
    {
        std::lock_guard<std::mutex> lock(s_Lock);
        left.swap(s_Queue);
    }
    freeAll(left);
}

bool waitForNextFrame(VIDEO_FRAME_HANDLE* handle, PDECODE_UNIT* du)
{
    if (delayMs() <= 0) {
        return LiWaitForNextVideoFrame(handle, du);
    }

    std::unique_lock<std::mutex> lock(s_Lock);
    for (;;) {
        if (s_WakePending) {
            s_WakePending = false;
            return false;
        }
        uint64_t now = LiGetMicroseconds();
        if (popDue(du, handle, now)) {
            return true;
        }
        if (s_Queue.empty()) {
            s_Cond.wait_for(lock, std::chrono::milliseconds(100));
        }
        else {
            s_Cond.wait_for(lock, std::chrono::microseconds(s_Queue.front().dueUs - now));
        }
    }
}

bool pollNextFrame(VIDEO_FRAME_HANDLE* handle, PDECODE_UNIT* du)
{
    if (delayMs() <= 0) {
        return LiPollNextVideoFrame(handle, du);
    }

    std::lock_guard<std::mutex> lock(s_Lock);
    return popDue(du, handle, LiGetMicroseconds());
}

void completeFrame(VIDEO_FRAME_HANDLE handle, int drStatus)
{
    LiCompleteVideoFrame(handle, drStatus);

    // moonlight-common-c flushes its queue and waits for an IDR frame now; what we hold would
    // only fail to decode or show garbage until then, so do the same here.
    if (drStatus == DR_NEED_IDR && delayMs() > 0) {
        flushUntilIdr();
    }
}

void wakeWait()
{
    if (delayMs() <= 0) {
        LiWakeWaitForVideoFrame();
        return;
    }
    {
        std::lock_guard<std::mutex> lock(s_Lock);
        s_WakePending = true;
    }
    s_Cond.notify_all();
}

void flushUntilIdr()
{
    if (delayMs() <= 0) {
        return;
    }

    std::deque<Held> dropped;
    {
        std::lock_guard<std::mutex> lock(s_Lock);
        auto idr = std::find_if(s_Queue.begin(), s_Queue.end(),
                                [](const Held& h) { return h.du->frameType == FRAME_TYPE_IDR; });
        dropped.insert(dropped.end(), s_Queue.begin(), idr);
        s_Queue.erase(s_Queue.begin(), idr);
        s_DropUntilIdr = s_Queue.empty();
    }
    if (!dropped.empty()) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "CoView playout buffer: dropped %d held frames waiting for an IDR frame",
                    (int)dropped.size());
    }
    freeAll(dropped);
}

}

// Audio

void AudioDelayLine::start(int delayMs, uint64_t packetDurationUs, std::function<void(char*, int)> play)
{
    if (delayMs <= 0 || m_Running || packetDurationUs == 0) {
        return;
    }
    m_Play = std::move(play);
    m_DelayUs = (uint64_t)delayMs * 1000;
    m_PacketDurationUs = packetDurationUs;
    m_Count = 0;
    m_Clock = ArrivalClock();
    m_Stopping = false;
    m_Running = true;
    m_Thread = std::thread(&AudioDelayLine::run, this);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "CoView playout buffer: audio held back %d ms", delayMs);
}

void AudioDelayLine::stop()
{
    if (!m_Running) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(m_Lock);
        m_Stopping = true;
    }
    m_Cond.notify_all();
    m_Thread.join();
    m_Queue.clear();
    m_Running = false;
}

void AudioDelayLine::push(const char* data, int length)
{
    // Packets come one per packet duration, lost ones included (as nullptr), so their count is
    // the sender's clock.
    uint64_t arrival = LiGetMicroseconds();
    uint64_t due = m_Clock.due(arrival, m_Count * m_PacketDurationUs, m_DelayUs);
    m_Count++;

    Packet p;
    p.dueUs = due;
    p.lost = data == nullptr;
    if (!p.lost) {
        p.data.assign(data, data + length);
    }

    {
        std::lock_guard<std::mutex> lock(m_Lock);
        m_Queue.push_back(std::move(p));
        if (m_Queue.size() > kMaxAudioPackets) {
            m_Queue.pop_front();
        }
    }
    m_Cond.notify_all();
}

void AudioDelayLine::run()
{
    if (SDL_SetThreadPriority(SDL_THREAD_PRIORITY_HIGH) < 0) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Unable to set audio delay thread to high priority: %s",
                    SDL_GetError());
    }

    std::unique_lock<std::mutex> lock(m_Lock);
    while (!m_Stopping) {
        if (m_Queue.empty()) {
            m_Cond.wait_for(lock, std::chrono::milliseconds(100));
            continue;
        }
        uint64_t now = LiGetMicroseconds();
        if (m_Queue.front().dueUs > now) {
            m_Cond.wait_for(lock, std::chrono::microseconds(m_Queue.front().dueUs - now));
            continue;
        }

        Packet p = std::move(m_Queue.front());
        m_Queue.pop_front();
        if (now - p.dueUs > kAudioLateUs) {
            continue;
        }

        lock.unlock();
        if (p.lost) {
            m_Play(nullptr, 0);
        }
        else {
            m_Play(p.data.data(), (int)p.data.size());
        }
        lock.lock();
    }
}

}
