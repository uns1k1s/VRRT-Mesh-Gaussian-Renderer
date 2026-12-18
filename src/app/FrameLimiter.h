#pragma once
#include <windows.h>
#include <algorithm>
#include <chrono>
#include <memory>
#include <thread>

class FrameLimiter
{
  public:
    using Clock = std::chrono::steady_clock;

    void Wait(Clock::time_point frameStart, unsigned fps)
    {
        if (fps == 0)
        {
            activeLimit_ = 0;
            return;
        }
        if (fps != activeLimit_)
        {
            activeLimit_ = fps;
            deadline_ = frameStart;
        }
        const auto period = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(1.0 / fps));
        deadline_ += period;
        const auto now = Clock::now();
        if (now >= deadline_)
        {
            if (now - deadline_ >= period)
                deadline_ = now;
            return;
        }

        // Ordinary Sleep on Windows can overshoot a 33 ms frame by a full scheduler tick.
        if (!timer_)
        {
            timer_.reset(CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                                TIMER_MODIFY_STATE | SYNCHRONIZE));
            if (!timer_)
                timer_.reset(CreateWaitableTimerW(nullptr, FALSE, nullptr));
        }
        using TimerTicks = std::chrono::duration<long long, std::ratio<1, 10000000>>;
        LARGE_INTEGER due{};
        due.QuadPart = -(std::max)(1LL, std::chrono::duration_cast<TimerTicks>(deadline_ - now).count());
        if (!timer_ || !SetWaitableTimer(timer_.get(), &due, 0, nullptr, nullptr, FALSE) ||
            WaitForSingleObject(timer_.get(), INFINITE) != WAIT_OBJECT_0)
            std::this_thread::sleep_until(deadline_);
    }

  private:
    std::unique_ptr<void, decltype(&CloseHandle)> timer_{nullptr, &CloseHandle};
    Clock::time_point deadline_{};
    unsigned activeLimit_ = 0;
};
