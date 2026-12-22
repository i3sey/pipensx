#include "switch_performance.hpp"

extern "C" {
#include "../core/util.h"
}

#include <switch.h>

#include <atomic>
#include <cmath>
#include <cstring>
#include <malloc.h>

namespace pipensx {

namespace {

void logFailure(const char* operation, Result result) {
    log_msg("[performance] %s failed: 0x%08x\n", operation,
            static_cast<unsigned int>(result));
}

} // namespace

bool switchSystemSleepSupported() {
    const auto type = appletGetAppletType();
    return ((type == AppletType_Application || type == AppletType_SystemApplication) &&
            hosversionAtLeast(10, 0, 0)) ||
           ((type == AppletType_LibraryApplet || type == AppletType_OverlayApplet) &&
            hosversionAtLeast(15, 0, 0)) || type == AppletType_SystemApplet;
}

bool switchRequestSystemSleep() {
    if (!switchSystemSleepSupported()) return false;
    const auto type = appletGetAppletType();
    const Result result = type == AppletType_Application ||
                          type == AppletType_SystemApplication
        ? appletRequestToSleep() : appletStartSleepSequence(true);
    if (R_FAILED(result)) {
        logFailure("request system sleep", result);
        return false;
    }
    return true;
}

bool switchReadBatteryStatus(uint32_t& chargePercent, bool& charging) {
    u32 percent = 0;
    Result rc = psmGetBatteryChargePercentage(&percent);
    if (R_FAILED(rc)) {
        logFailure("read battery percentage", rc);
        return false;
    }
    PsmChargerType charger = PsmChargerType_Unconnected;
    rc = psmGetChargerType(&charger);
    if (R_FAILED(rc)) {
        logFailure("read charger type", rc);
        return false;
    }
    chargePercent = static_cast<uint32_t>(percent);
    charging = (charger != PsmChargerType_Unconnected);
    return true;
}

void switchPlayCompletionSound() {
    static std::atomic<bool> playing{false};
    bool expected = false;
    if (!playing.compare_exchange_strong(expected, true))
        return;

    struct Guard {
        std::atomic<bool>& flag;
        ~Guard() { flag.store(false); }
    } guard{playing};

    Result rc = audoutInitialize();
    if (R_FAILED(rc)) {
        logFailure("audoutInitialize", rc);
        return;
    }
    rc = audoutStartAudioOut();
    if (R_FAILED(rc)) {
        logFailure("audoutStartAudioOut", rc);
        audoutExit();
        return;
    }

    const u32 sampleRate = audoutGetSampleRate() ? audoutGetSampleRate() : 48000;
    const u32 channels = audoutGetChannelCount() ? audoutGetChannelCount() : 2;
    const PcmFormat fmt = audoutGetPcmFormat();
    if (fmt != PcmFormat_Int16) {
        log_msg("[performance] unsupported audout PCM format: %d\n",
                static_cast<int>(fmt));
        audoutStopAudioOut();
        audoutExit();
        return;
    }

    // Short pleasant two-note chime (C5 -> G5), ~320 ms total.
    const size_t totalFrames = (static_cast<size_t>(sampleRate) * 32) / 100;
    const size_t splitFrame = totalFrames / 2;
    const size_t dataSize = totalFrames * channels * sizeof(int16_t);
    const size_t bufSize = (dataSize + 0xFFFu) & ~static_cast<size_t>(0xFFFu);
    auto* pcm = static_cast<int16_t*>(memalign(0x1000, bufSize));
    if (!pcm) {
        audoutStopAudioOut();
        audoutExit();
        return;
    }
    std::memset(pcm, 0, bufSize);

    constexpr double kPi = 3.14159265358979323846;
    const double invRate = 1.0 / static_cast<double>(sampleRate);
    for (size_t i = 0; i < totalFrames; ++i) {
        const bool second = i >= splitFrame;
        const size_t noteIdx = second ? (i - splitFrame) : i;
        const size_t noteLen = second ? (totalFrames - splitFrame) : splitFrame;
        const double freq = second ? 783.99 : 523.25;
        const double pos = static_cast<double>(noteIdx) / static_cast<double>(noteLen);
        const double attack = pos < 0.08 ? (pos / 0.08) : 1.0;
        const double release = 1.0 - pos;
        const double env = attack * release * release;
        const double sample =
            std::sin(2.0 * kPi * freq * static_cast<double>(noteIdx) * invRate);
        const int16_t val = static_cast<int16_t>(sample * env * 9000.0);
        for (u32 c = 0; c < channels; ++c)
            pcm[i * channels + c] = val;
    }

    AudioOutBuffer buf {};
    buf.next = nullptr;
    buf.buffer = pcm;
    buf.buffer_size = bufSize;
    buf.data_size = dataSize;
    buf.data_offset = 0;

    AudioOutBuffer* released = nullptr;
    rc = audoutPlayBuffer(&buf, &released);
    if (R_FAILED(rc))
        logFailure("audoutPlayBuffer", rc);

    free(pcm);
    audoutStopAudioOut();
    audoutExit();
}

SwitchPerformanceController::~SwitchPerformanceController() {
    startupBoost_ = false;
    deactivate();
}

void SwitchPerformanceController::setActive(bool active) {
    if (active == active_)
        return;
    active_ = active;
    if (active)
        activate();
    else
        deactivate();
}

void SwitchPerformanceController::setStartupBoost(bool enabled) {
    if (enabled == startupBoost_)
        return;
    startupBoost_ = enabled;
    updateCpuBoost();
}

void SwitchPerformanceController::updateCpuBoost() {
    const bool wantBoost = active_ || startupBoost_;
    if (wantBoost && !cpuBoostApplied_ && hosversionAtLeast(7, 0, 0)) {
        Result result = appletSetCpuBoostMode(ApmCpuBoostMode_FastLoad);
        if (R_SUCCEEDED(result))
            cpuBoostApplied_ = true;
        else
            logFailure("enable CPU boost", result);
    } else if (!wantBoost && cpuBoostApplied_) {
        Result result = appletSetCpuBoostMode(ApmCpuBoostMode_Normal);
        if (R_SUCCEEDED(result))
            cpuBoostApplied_ = false;
        else
            logFailure("disable CPU boost", result);
    }
}

void SwitchPerformanceController::activate() {
    updateCpuBoost();

    if (!autoSleepChanged_ && hosversionAtLeast(5, 0, 0)) {
        ensureAwake();
    }
}

bool SwitchPerformanceController::ensureAwake() {
    if (!active_)
        return true;
    if (!hosversionAtLeast(5, 0, 0))
        return false;
    bool previous = previousAutoSleepDisabled_;
    if (!autoSleepChanged_) {
        Result result = appletIsAutoSleepDisabled(&previous);
        if (R_FAILED(result)) {
            logFailure("read auto-sleep state", result);
            return false;
        }
    }
    Result result = appletSetAutoSleepDisabled(true);
    if (R_SUCCEEDED(result)) {
        previousAutoSleepDisabled_ = previous;
        autoSleepChanged_ = true;
        return true;
    }
    logFailure("disable auto-sleep", result);
    return false;
}

void SwitchPerformanceController::keepDisplayOn(uint64_t nowMs) {
    if (!active_) return;
    if (lastDisplayActivityMs_ && nowMs >= lastDisplayActivityMs_ &&
        nowMs - lastDisplayActivityMs_ < 15000) return;
    lastDisplayActivityMs_ = nowMs;
    ensureAwake();
    if (hosversionAtLeast(2, 0, 0)) {
        const Result result = appletReportUserIsActive();
        if (R_FAILED(result)) logFailure("keep display active", result);
    }
}

void SwitchPerformanceController::deactivate() {
    lastDisplayActivityMs_ = 0;
    updateCpuBoost();

    if (autoSleepChanged_) {
        Result result =
            appletSetAutoSleepDisabled(previousAutoSleepDisabled_);
        if (R_SUCCEEDED(result))
            autoSleepChanged_ = false;
        else
            logFailure("restore auto-sleep state", result);
    }
}

} // namespace pipensx
