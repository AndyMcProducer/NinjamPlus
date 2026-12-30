#include "PluginProcessor.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <atomic>
#include <thread>
#include <vector>

#if JUCE_WINDOWS
 #define NOMINMAX
 #include <windows.h>
 #include <psapi.h>
 #include <tlhelp32.h>
 #include <intrin.h>
#endif

int NinjamVst3AudioProcessor::measurePendingIntervalForIntegrationTest(int ageMs, bool withAudioGuid, bool hasPlaybackBoundary)
{
    const juce::String sender = "startup-probe";
    const juce::String pendingKey = sender + ":0";
    const juce::String guid = "0123456789abcdef0123456789abcdef";
    const double nowMs = juce::Time::getMillisecondCounterHiRes();
    constexpr long long playbackSample = 1000000;
    {
        const juce::ScopedLock lock(intervalSyncAnnouncementLock);
        auto& pending = pendingRemoteIntervalStartsByUser[pendingKey];
        pending.senderKey = sender;
        pending.remoteInterval = 0;
        pending.remoteBeat = 0;
        pending.receivedAtMs = nowMs - ageMs;
        pending.receivedSampleCount = playbackSample - (long long)std::llround(ageMs * getSampleRate() / 1000.0);
        pending.audioGuidHex = withAudioGuid ? guid : juce::String();
        if (hasPlaybackBoundary)
            remoteAudioPlaybackBoundariesByUser[sender][guid] = { playbackSample, nowMs };
    }
    processPendingRemoteAudioPlaybackBoundaries(2000.0);
    processPendingIntervalSyncMarkers(0, playbackSample, 2000.0);
    bool diagnosticEvidenceValid = !hasPlaybackBoundary;
    if (hasPlaybackBoundary)
    {
        const auto diagnostic = getSyncDiagnosticState();
        const auto measurements = diagnostic.getProperty("measurements", juce::var());
        if (const auto* entries = measurements.getArray())
            for (const auto& entry : *entries)
                if (entry.getProperty("audioGuid", juce::var()).toString() == guid)
                    diagnosticEvidenceValid = entry.getProperty("basis", juce::var()).toString() == "audio-guid"
                        && (juce::int64) entry.getProperty("playbackSample", juce::var()) == playbackSample
                        && (double) entry.getProperty("captureIntervalMs", juce::var()) == 2000.0;
    }
    const juce::ScopedLock lock(intervalSyncAnnouncementLock);
    const auto measured = remoteLatencyAverageByUser.find(sender);
    const int result = measured == remoteLatencyAverageByUser.end()
        ? -1 : (int)std::llround(measured->second.lastMeasurementMs);
    pendingRemoteIntervalStartsByUser.erase(pendingKey);
    remoteAudioPlaybackBoundariesByUser.erase(sender);
    remoteLatencyAverageByUser.erase(sender);
    return diagnosticEvidenceValid ? result : -2;
}

bool NinjamVst3AudioProcessor::verifyLateAudioGuidForIntegrationTest()
{
    const juce::String sender = "late-guid-probe";
    constexpr long long playbackSample = 1000000;
    bool ok = true;
    for (int marker = 0; marker < 3; ++marker)
    {
        const auto key = sender + ":" + juce::String(marker);
        const auto guid = juce::String::repeatedString("a", 31) + juce::String(marker);
        const double now = juce::Time::getMillisecondCounterHiRes();
        auto& pending = pendingRemoteIntervalStartsByUser[key];
        pending.senderKey = sender;
        pending.remoteInterval = marker;
        pending.audioGuidHex = guid;
        pending.receivedAtMs = now - 3990.0;
        pending.receivedSampleCount = playbackSample - (long long)std::llround(3990.0 * getSampleRate() / 1000.0);
        // Repeated timer/beat polls must neither consume nor measure an
        // unmatched GUID, even after the former 1.5-interval timeout.
        processPendingIntervalSyncMarkers(0, playbackSample, 2000.0);
        processPendingIntervalSyncMarkers(0, playbackSample, 2000.0);
        const auto before = remoteLatencyAverageByUser.find(sender);
        ok = ok && pendingRemoteIntervalStartsByUser.count(key) == 1
            && remoteLatencyFirmDelayMsByUser.count(sender) == 0
            && (before == remoteLatencyAverageByUser.end() ? 0 : before->second.sampleCount) == marker;
        remoteAudioPlaybackBoundariesByUser[sender][guid] = { playbackSample, now };
        processPendingRemoteAudioPlaybackBoundaries(2000.0);
        processPendingRemoteAudioPlaybackBoundaries(2000.0);
        const auto after = remoteLatencyAverageByUser.find(sender);
        ok = ok && after != remoteLatencyAverageByUser.end()
            && after->second.sampleCount == marker + 1
            && std::abs(after->second.lastMeasurementMs - 5990.0) < 1.0
            && after->second.measurementBasis == "audio-guid"
            && pendingRemoteIntervalStartsByUser.count(key) == 0;
    }
    const auto published = remoteLatencyFirmDelayMsByUser.find(sender);
    ok = ok && published != remoteLatencyFirmDelayMsByUser.end() && published->second == 5990;
    auto& expired = pendingRemoteIntervalStartsByUser[sender + ":expired"];
    expired.senderKey = sender;
    expired.audioGuidHex = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
    expired.receivedSampleCount = 1;
    expired.receivedAtMs = juce::Time::getMillisecondCounterHiRes() - 6100.0;
    processPendingIntervalSyncMarkers(0, playbackSample, 2000.0);
    ok = ok && pendingRemoteIntervalStartsByUser.count(sender + ":expired") == 0;
    for (int marker = 0; marker < 3; ++marker)
        pendingRemoteIntervalStartsByUser.erase(sender + ":" + juce::String(marker));
    remoteAudioPlaybackBoundariesByUser.erase(sender);
    remoteLatencyAverageByUser.erase(sender);
    remoteLatencyFirmDelayMsByUser.erase(sender);
    remoteLatencyLastAppliedIntervalByUser.erase(sender);
    lastRemoteServerLatencyMsByUser.erase(sender);
    remoteVideoBufferRefreshIdByUser.erase(sender);
    std::cout << (ok ? "PASS" : "FAIL") << ": late GUID retained, matched once, published 5990 ms, expired when absent" << std::endl;
    return ok;
}

bool NinjamVst3AudioProcessor::testNtpPlaybackCorrelationForIntegrationTest()
{
    // No server, camera, or NTP availability is needed for these timing cases.
    if (ntpSyncFuture.valid())
        ntpSyncFuture.wait();
    const double nowMs = juce::Time::getMillisecondCounterHiRes();
    constexpr double sourceNtpMs = 1700000000000.0;
    const juce::String guid = "0123456789abcdef0123456789abcdef";
    auto queue = [&](const juce::String& user, double captureMs)
    {
        PendingRemoteIntervalStart pending;
        pending.senderKey = user;
        pending.remoteInterval = 1;
        pending.remoteBeat = 0;
        pending.audioGuidHex = guid;
        pending.ntpSynced = true;
        pending.ntpBpi1TimeMs = captureMs;
        pending.receivedSampleCount = 1000000; // deliberately after playback
        pending.receivedAtMs = nowMs;
        pendingRemoteIntervalStartsByUser[user + ":1"] = pending;
    };
    auto check = [](bool condition, const char* message)
    {
        if (!condition)
            std::cerr << "FAIL: " << message << std::endl;
        return condition;
    };
    queue("alpha", sourceNtpMs);
    remoteAudioPlaybackBoundariesByUser["alpha"]["wrong-guid"] = { 1000, nowMs, sourceNtpMs + 100.0 };
    processPendingRemoteAudioPlaybackBoundaries(2000.0);
    if (!check(remoteLatencyFirmDelayMsByUser.count("alpha") == 0
               && pendingRemoteIntervalStartsByUser.count("alpha:1") == 1,
               "must wait for the exact audio GUID")) return false;

    // Timer/message arrival and the current interval are intentionally much later.
    currentAudioIntervalStartNtpMs.store(sourceNtpMs + 9500.0);
    localNtpIntervalStartMsByInterval[getDisplayIntervalIndex()] = sourceNtpMs + 9500.0;
    remoteAudioPlaybackBoundariesByUser["alpha"][guid] = { 1000, nowMs - 5000.0, sourceNtpMs + 2500.0 };
    vdoVideoSyncEnabled.store(true);
    videoHelperRunning.store(true);
    processPendingRemoteAudioPlaybackBoundaries(2000.0);
    videoHelperRunning.store(false);
    vdoVideoSyncEnabled.store(false);
    if (!check(remoteVideoBufferRefreshIdByUser.count("alpha") != 0
               && intervalHelperPayloadForceWrite.load(),
               "NTP buffer must request a VDO helper refresh")) return false;
    if (!check(remoteLatencyFirmDelayMsByUser["alpha"] == 2500,
               "late tag must use stored playback NTP, not arrival or current interval")) return false;
    queue("alpha", sourceNtpMs - 1000.0);
    processPendingRemoteAudioPlaybackBoundaries(2000.0);
    if (!check(remoteLatencyFirmDelayMsByUser["alpha"] == 2500,
               "duplicate must not rebuffer a synchronized peer")) return false;

    // Only a lasting, consistent shift may replace a synchronized buffer.
    auto alphaReading = [&](double delayMs)
    {
        queue("alpha", sourceNtpMs);
        remoteAudioPlaybackBoundariesByUser["alpha"][guid] = { 1000, nowMs, sourceNtpMs + delayMs };
        processPendingRemoteAudioPlaybackBoundaries(2000.0);
        return remoteLatencyFirmDelayMsByUser["alpha"];
    };
    alphaReading(2500.0);
    if (!check(alphaReading(3000.0) == 2500 && alphaReading(3010.0) == 2500 && alphaReading(2510.0) == 2500
               && alphaReading(3000.0) == 2500 && alphaReading(3010.0) == 2500,
               "transient shifts must not rebuffer")) return false;
    if (!check(alphaReading(2990.0) == 3000, "three agreeing readings must correct a lasting shift")) return false;
    if (!check(alphaReading(4000.0) == 3000 && alphaReading(5000.0) == 3000 && alphaReading(6000.0) == 3000,
               "scattered readings must not rebuffer")) return false;
    if (!check(alphaReading(3150.0) == 3000 && alphaReading(3150.0) == 3000 && alphaReading(3150.0) == 3000,
               "small drift must not rebuffer")) return false;
    alphaReading(2500.0); alphaReading(2500.0);
    if (!check(alphaReading(2500.0) == 2500, "a later shift must be corrected too")) return false;

    // A provisional legacy estimate must not prevent the first NTP correction.
    remoteLatencyFirmDelayMsByUser["beta"] = 1500;
    remoteLatencyLastAppliedIntervalByUser["beta"] = 0;
    queue("beta", sourceNtpMs);
    remoteAudioPlaybackBoundariesByUser["beta"][guid] = { 1000, nowMs, sourceNtpMs + 3700.0 };
    processPendingRemoteAudioPlaybackBoundaries(2000.0);
    if (!check(remoteLatencyFirmDelayMsByUser["beta"] == 3700
               && remoteLatencyFirmDelayMsByUser["alpha"] == 2500,
               "each peer must retain its own delay")) return false;

    for (const double invalidPlayback : { 0.0, sourceNtpMs - 1.0, sourceNtpMs + 120001.0,
                                          std::numeric_limits<double>::quiet_NaN() })
    {
        queue("invalid", sourceNtpMs);
        remoteAudioPlaybackBoundariesByUser["invalid"][guid] = { 1000, nowMs, invalidPlayback };
        processPendingRemoteAudioPlaybackBoundaries(2000.0);
        if (!check(remoteLatencyFirmDelayMsByUser.count("invalid") == 0,
                   "invalid clock must not lock in zero or excessive buffer")) return false;
    }

    invalidateIntervalSyncLatencyState(false);
    queue("alpha", sourceNtpMs);
    remoteAudioPlaybackBoundariesByUser["alpha"][guid] = { 1000, nowMs, sourceNtpMs + 4200.0 };
    processPendingRemoteAudioPlaybackBoundaries(2000.0);
    if (!check(remoteLatencyFirmDelayMsByUser["alpha"] == 4200,
               "timing/session reset must allow a fresh NTP delay")) return false;

    ntpSynced.store(true);
    ntpOffsetMs.store(0.0);
    restartVdoSyncForTimingChange(140.0, 16);
    if (!check(remoteLatencyFirmDelayMsByUser.empty() && remoteNtpBufferAppliedByUser.empty()
               && pendingRemoteIntervalStartsByUser.empty() && forceIntervalSyncResend.load(),
               "BPM change must invalidate every peer and request fresh sync messages")) return false;
    const double changedAtNtpMs = earliestVdoSyncCaptureNtpMs;
    queue("alpha", changedAtNtpMs - 1000.0);
    remoteAudioPlaybackBoundariesByUser["alpha"][guid] = { 1000, nowMs, changedAtNtpMs + 2500.0 };
    processPendingRemoteAudioPlaybackBoundaries(2000.0);
    if (!check(remoteLatencyFirmDelayMsByUser.count("alpha") == 0,
               "old-tempo recording must not satisfy the new BPM sync")) return false;
    queue("alpha", changedAtNtpMs + 100.0);
    processPendingRemoteAudioPlaybackBoundaries(2000.0);
    if (!check(remoteLatencyFirmDelayMsByUser["alpha"] == 2400,
               "fresh post-BPM audio must calculate a new buffer")) return false;
    forceIntervalSyncResend.store(false);
    restartVdoSyncForTimingChange(140.0, 16);
    if (!check(remoteLatencyFirmDelayMsByUser["alpha"] == 2400 && !forceIntervalSyncResend.load(),
               "same-tempo announcements from other peers must not erase fresh sync")) return false;
    restartVdoSyncForTimingChange(100.0, 16);
    if (!check(remoteLatencyFirmDelayMsByUser.empty() && forceIntervalSyncResend.load(),
               "a subsequent BPM change must restart synchronization again")) return false;

    // A peer can enter the new tempo before our local interval boundary.
    // Exercise the real message parser and exact-GUID playback correlation.
    cachedNinjamBpm.store(100.0f);
    cachedNinjamBpi.store(16);
    vdoVideoSyncEnabled.store(true);
    earliestVdoSyncCaptureNtpMs = sourceNtpMs + 100000.0;
    double cutoff = earliestVdoSyncCaptureNtpMs;
    auto tempoCase = [&](const char* name, double captureStart, double captureEnd,
                         double audioBpm, int audioBpi, bool metadata,
                         double playback, bool expected, bool withGuid = true)
    {
        juce::DynamicObject::Ptr tag = new juce::DynamicObject();
        tag->setProperty("userId", name);
        tag->setProperty("syncSessionId", "tempo-session");
        tag->setProperty("intervalIndex", 30);
        tag->setProperty("intervalAbsolute", 30);
        tag->setProperty("beatIndex", 0);
        tag->setProperty("bpm", (double)getBPM());
        tag->setProperty("bpi", getBPI());
        if (withGuid)
            tag->setProperty("audioGuid", guid);
        tag->setProperty("audioNtpStartTimeMs", captureStart);
        tag->setProperty("ntpBpi1TimeMs", captureEnd);
        tag->setProperty("ntpSynced", true);
        if (metadata)
        {
            tag->setProperty("audioBpm", audioBpm);
            tag->setProperty("audioBpi", audioBpi);
            tag->setProperty("audioNtpEndTimeMs", captureEnd);
        }
        processSyncSignal(name, "intervalSyncTag", juce::JSON::toString(juce::var(tag.get())), "VDO");
        remoteAudioPlaybackBoundariesByUser[name][guid] = { 1000, nowMs, playback };
        processPendingRemoteAudioPlaybackBoundaries(60000.0 * getBPI() / getBPM());
        const auto found = remoteLatencyFirmDelayMsByUser.find(name);
        return check(expected ? found != remoteLatencyFirmDelayMsByUser.end()
                                && found->second == (int)std::llround(playback - captureStart)
                              : found == remoteLatencyFirmDelayMsByUser.end(), name);
    };
    if (!tempoCase("new-tempo-before-local-cutoff", cutoff - 1200.0, cutoff + 8400.0,
                   100.0, 16, true, cutoff + 9000.0, true)) return false;
    if (!tempoCase("old-capture-with-new-marker-bpm", cutoff - 1200.0, cutoff + 6800.0,
                   120.0, 16, true, cutoff + 9000.0, false)) return false;
    if (!tempoCase("old-bpi-with-new-marker-bpi", cutoff - 1200.0, cutoff + 3600.0,
                   100.0, 8, true, cutoff + 9000.0, false)) return false;
    if (!tempoCase("delayed-old-same-tempo-recording", cutoff - 10800.0, cutoff - 1200.0,
                   100.0, 16, true, cutoff + 9000.0, false)) return false;
    if (!tempoCase("playback-before-current-change", cutoff - 1200.0, cutoff + 8400.0,
                   100.0, 16, true, cutoff - 100.0, false)) return false;
    if (!tempoCase("legacy-pre-change-keeps-cutoff", cutoff - 1200.0, cutoff + 8400.0,
                   100.0, 16, false, cutoff + 9000.0, false)) return false;
    if (!tempoCase("legacy-post-change-still-accepted", cutoff + 100.0, cutoff + 9700.0,
                   100.0, 16, false, cutoff + 10000.0, true)) return false;
    if (!tempoCase("missing-completion-time", cutoff - 1200.0, 0.0,
                   100.0, 16, true, cutoff + 9000.0, false)) return false;
    if (!tempoCase("invalid-captured-tempo", cutoff - 1200.0, cutoff + 8400.0,
                   0.0, 16, true, cutoff + 9000.0, false)) return false;
    if (!tempoCase("invalid-captured-bpi", cutoff - 1200.0, cutoff + 8400.0,
                   100.0, 0, true, cutoff + 9000.0, false)) return false;
    if (!tempoCase("reversed-recording-times", cutoff - 1200.0, cutoff - 1300.0,
                   100.0, 16, true, cutoff + 9000.0, false)) return false;
    if (!tempoCase("missing-guid-cannot-bypass-cutoff", cutoff - 1200.0, cutoff + 8400.0,
                   100.0, 16, true, cutoff + 9000.0, false, false)) return false;
    if (!tempoCase("long-delay-preserved", cutoff - 1200.0, cutoff + 8400.0,
                   100.0, 16, true, cutoff + 118800.0, true)) return false;
    if (!tempoCase("excessive-delay-still-rejected", cutoff - 1200.0, cutoff + 8400.0,
                   100.0, 16, true, cutoff + 118801.0, false)) return false;

    // Returning to the same BPM must not revive recordings from its old phase.
    restartVdoSyncForTimingChange(120.0, 16);
    restartVdoSyncForTimingChange(100.0, 16);
    cutoff += 20000.0;
    earliestVdoSyncCaptureNtpMs = cutoff;
    if (!tempoCase("aba-old-phase-rejected", cutoff - 21200.0, cutoff - 11600.0,
                   100.0, 16, true, cutoff + 9000.0, false)) return false;
    if (!tempoCase("aba-current-phase-accepted", cutoff - 1200.0, cutoff + 8400.0,
                   100.0, 16, true, cutoff + 9000.0, true)) return false;
    forceIntervalSyncResend.store(false);
    restartVdoSyncForTimingChange(100.0, 16);
    if (!check(remoteLatencyFirmDelayMsByUser["aba-current-phase-accepted"] == 10200
               && !forceIntervalSyncResend.load(),
               "duplicate tempo announcement must preserve early valid correction")) return false;

    cachedNinjamBpi.store(8);
    restartVdoSyncForTimingChange(100.0, 8);
    cutoff += 10000.0;
    earliestVdoSyncCaptureNtpMs = cutoff;
    if (!tempoCase("bpi-transition-old-recording", cutoff - 1200.0, cutoff + 8400.0,
                   100.0, 16, true, cutoff + 4000.0, false)) return false;
    if (!tempoCase("bpi-transition-current-recording", cutoff - 1200.0, cutoff + 3600.0,
                   100.0, 8, true, cutoff + 4000.0, true)) return false;

    // A synced peer must still get a buffer when our own NTP is blocked, and
    // that buffer must follow a lasting shift.
    ntpSynced.store(false);
    earliestVdoSyncCaptureNtpMs = 0.0;
    const double fallbackIntervalMs = 60000.0 * getBPI() / getBPM();
    int fallbackInterval = 100;
    auto fallbackReading = [&](double playbackOffsetMs)
    {
        ++fallbackInterval;
        const auto fallbackGuid = juce::String::toHexString(fallbackInterval).paddedLeft('0', 32);
        juce::DynamicObject::Ptr tag = new juce::DynamicObject();
        tag->setProperty("userId", "no-local-ntp");
        tag->setProperty("syncSessionId", "fallback-session");
        tag->setProperty("intervalIndex", fallbackInterval);
        tag->setProperty("intervalAbsolute", fallbackInterval);
        tag->setProperty("beatIndex", 0);
        tag->setProperty("bpm", (double)getBPM());
        tag->setProperty("bpi", getBPI());
        tag->setProperty("audioGuid", fallbackGuid);
        tag->setProperty("ntpSynced", true);
        tag->setProperty("ntpBpi1TimeMs", sourceNtpMs);
        processSyncSignal("no-local-ntp", "intervalSyncTag", juce::JSON::toString(juce::var(tag.get())), "VDO");
        const long long playbackSample = intervalSyncSampleCounter.load()
            + (long long)std::llround(playbackOffsetMs * getSampleRate() / 1000.0);
        remoteAudioPlaybackBoundariesByUser["no-local-ntp"][fallbackGuid] = { playbackSample, nowMs, 0.0 };
        processPendingRemoteAudioPlaybackBoundaries(fallbackIntervalMs);
        const auto found = remoteLatencyFirmDelayMsByUser.find("no-local-ntp");
        return found == remoteLatencyFirmDelayMsByUser.end() ? -1 : found->second;
    };
    fallbackReading(1000.0); fallbackReading(1000.0);
    if (!check(std::abs(fallbackReading(1000.0) - (int)std::llround(fallbackIntervalMs + 1000.0)) <= 1,
               "missing local NTP must fall back to interval timing")) return false;
    for (int reading = 0; reading < 12; ++reading)
        fallbackReading(1600.0);
    if (!check(std::abs(fallbackReading(1600.0) - (int)std::llround(fallbackIntervalMs + 1600.0)) <= 200,
               "interval timing must follow a lasting shift")) return false;

    // An adjusted system clock must invalidate the old offset; a steady one must not.
    ntpSynced.store(true);
    ntpSyncInProgress.store(false);
    lastNtpSyncAttemptMs = juce::Time::getMillisecondCounterHiRes();
    const double wallMinusMonotonicMs = (double)juce::Time::currentTimeMillis()
        - juce::Time::getMillisecondCounterHiRes();
    ntpSyncWallMinusMonotonicMs.store(wallMinusMonotonicMs);
    int attempts = ntpSyncAttemptCount;
    maintainNtpSync();
    if (!check(ntpSynced.load() && ntpSyncAttemptCount == attempts,
               "steady clock must not resync early")) return false;
    ntpSyncWallMinusMonotonicMs.store(wallMinusMonotonicMs - 700.0);
    maintainNtpSync();
    if (!check(ntpSyncAttemptCount == attempts + 1, "clock step must resync immediately")) return false;
    ntpSyncFuture.wait();
    ntpSynced.store(true);
    ntpSyncWallMinusMonotonicMs.store((double)juce::Time::currentTimeMillis()
        - juce::Time::getMillisecondCounterHiRes());
    lastNtpSyncAttemptMs = juce::Time::getMillisecondCounterHiRes() - 600001.0;
    attempts = ntpSyncAttemptCount;
    maintainNtpSync();
    if (!check(ntpSyncAttemptCount == attempts + 1, "a working clock must be rechecked")) return false;
    ntpSyncFuture.wait();
    vdoVideoSyncEnabled.store(false);

    // Exercise the sender's coherent completed-GUID/start-time snapshot.
    completedAudioIntervalGuidLow.store(1);
    completedAudioIntervalGuidHigh.store(2);
    completedAudioIntervalBoundarySampleCount.store(0);
    completedAudioIntervalStartNtpMs.store(sourceNtpMs);
    completedAudioIntervalEndNtpMs.store(sourceNtpMs + 8000.0);
    completedAudioIntervalBpm.store(120.0);
    completedAudioIntervalBpi.store(16);
    intervalSyncSampleCounter.store(480);
    juce::String emittedGuid;
    double offsetMs = 0.0, captureMs = 0.0, endMs = 0.0, captureBpm = 0.0;
    int captureBpi = 0;
    if (!check(getCompletedAudioIntervalGuidForSyncTag(emittedGuid, offsetMs, captureMs, endMs, captureBpm, captureBpi)
               && captureMs == sourceNtpMs && std::abs(offsetMs - 10.0) < 0.001
               && endMs == sourceNtpMs + 8000.0 && captureBpm == 120.0 && captureBpi == 16,
               "completed audio GUID must carry its own timestamps and tempo")) return false;
    completedAudioIntervalGuidSequence.store(1);
    if (!check(!getCompletedAudioIntervalGuidForSyncTag(emittedGuid, offsetMs, captureMs, endMs, captureBpm, captureBpi),
               "in-progress sender snapshot must not expose mixed timing")) return false;
    completedAudioIntervalGuidSequence.store(2);
    intervalSyncSampleCounter.store(24001);
    if (!check(!getCompletedAudioIntervalGuidForSyncTag(emittedGuid, offsetMs, captureMs, endMs, captureBpm, captureBpi),
               "stale sender snapshot must retain the 500 ms guard")) return false;
    resetIntervalSyncTimingCache();
    if (!check(currentAudioIntervalBpm.load() == 0.0 && currentAudioIntervalBpi.load() == 0
               && completedAudioIntervalBpm.load() == 0.0 && completedAudioIntervalBpi.load() == 0
               && completedAudioIntervalEndNtpMs.load() == 0.0,
               "reconnect must clear captured timing metadata")) return false;
    std::cout << "PASS: NTP GUID matching, late arrival, duplicate, per-peer, invalid clock, BPM/BPI transitions, legacy tags, long delay, and sender snapshot regressions"
              << std::endl;
    return true;
}

namespace
{
constexpr double sampleRate = 48000.0;
constexpr int blockSize = 480;

struct Client
{
    explicit Client(juce::String clientName, int outputPairs = 0, int samplesPerBlock = ::blockSize)
        : name(std::move(clientName)), blockSize(samplesPerBlock)
    {
        for (int bus = 1; bus < outputPairs; ++bus)
            if (auto* output = processor.getBus(false, bus))
                output->enable(true);
        processor.setChordDetectionEnabled(false);
        processor.setSamplePadsFeatureEnabled(false);
        processor.setAutoTuneEnabled(false);
        processor.setRateAndBufferSizeDetails(sampleRate, blockSize);
        processor.prepareToPlay(sampleRate, blockSize);
        audioChannels = juce::jmax(2, juce::jmax(processor.getTotalNumInputChannels(),
                                                 processor.getTotalNumOutputChannels()));
        std::cout << "phase: " << name << " audio channels=" << audioChannels << std::endl;
    }

    ~Client()
    {
        stopAudio();
        processor.disconnectFromServer();
        processor.releaseResources();
    }

    void tick()
    {
        if (firstTick)
            std::cout << "phase: " << name << " first timerCallback" << std::endl;
        processor.timerCallback();
        if (firstTick)
        {
            std::cout << "phase: " << name << " first tick complete" << std::endl;
            firstTick = false;
        }
    }

    void startAudio()
    {
        if (audioRunning.exchange(true))
            return;

        audioThread = std::thread([this]
        {
           #if JUCE_WINDOWS
            if (realtimePriority)
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
           #endif
            juce::AudioBuffer<float> audio(audioChannels, blockSize);
            juce::MidiBuffer midi;
            bool firstBlock = true;
            const double blockDurationMs = blockSize * 1000.0 / (sampleRate * clockRate);
            double nextBlockMs = juce::Time::getMillisecondCounterHiRes();
            std::ofstream inputCapture, outputCapture, clockCapture;
            juce::uint32 noiseState = name == "alpha" ? 57 : 93;
            if (captureLiveProbe)
            {
                const auto base = "test-results/live-" + name.toStdString();
                inputCapture.open(base + "-input.f32", std::ios::binary);
                outputCapture.open(base + "-output.f32", std::ios::binary);
                clockCapture.open(base + "-clock.txt");
            }
            while (audioRunning.load())
            {
                audio.clear();
                midi.clear();
                if (captureLiveProbe)
                {
                    clockCapture << juce::Time::currentTimeMillis() << '\n';
                    // Independent source signals allow correlation in both directions.
                    {
                        for (int sample = 0; sample < blockSize; ++sample)
                        {
                            noiseState ^= noiseState << 13;
                            noiseState ^= noiseState >> 17;
                            noiseState ^= noiseState << 5;
                            audio.setSample(0, sample, ((float)(noiseState & 65535u) / 32768.0f - 1.0f) * 0.2f);
                        }
                    }
                    inputCapture.write(reinterpret_cast<const char*>(audio.getReadPointer(0)), blockSize * sizeof(float));
                }
                if (sharedChannelTone)
                    for (int sample = 0; sample < blockSize; ++sample)
                        audio.setSample(0, sample, 0.2f * (float)std::sin(sample * 10.0 * juce::MathConstants<double>::twoPi / blockSize));
                if (referenceTone)
                {
                    const double wallMs = (double)juce::Time::currentTimeMillis();
                    for (int sample = 0; sample < blockSize; ++sample)
                    {
                        const double atMs = wallMs + sample * 1000.0 / sampleRate;
                        const auto event = (long long)std::floor(atMs / 5000.0);
                        const double phaseMs = atMs - (double)event * 5000.0;
                        const double frequency = 660.0 + (double)(event % 5) * 110.0;
                        const double envelope = phaseMs < 100.0
                            ? juce::jlimit(0.0, 1.0, juce::jmin(phaseMs / 5.0, (100.0 - phaseMs) / 5.0)) : 0.0;
                        audio.setSample(0, sample, (float)(0.15 * envelope * std::sin(phaseMs * frequency * juce::MathConstants<double>::twoPi / 1000.0)));
                    }
                }
                if (firstBlock)
                    std::cout << "phase: " << name << " first audio-thread processBlock" << std::endl;
                if (musicSource)
                {
                    // Loud and near-silent passages, because a quiet stream arrives in long bursts.
                    const double seconds = (double)musicSample / sampleRate;
                    const float level = std::fmod(seconds, 6.0) < 3.0 ? 0.25f : 0.002f;
                    for (int sample = 0; sample < blockSize; ++sample, ++musicSample)
                    {
                        noiseState ^= noiseState << 13;
                        noiseState ^= noiseState >> 17;
                        noiseState ^= noiseState << 5;
                        const double t = (double)musicSample / sampleRate;
                        const float noise = (float)(noiseState & 65535u) / 32768.0f - 1.0f;
                        audio.setSample(0, sample, level * (0.2f * noise
                            + 0.5f * (float)std::sin(t * 220.0 * juce::MathConstants<double>::twoPi)
                            + 0.3f * (float)std::sin(t * 1237.0 * juce::MathConstants<double>::twoPi)));
                    }
                }
                const auto blockStartTicks = juce::Time::getHighResolutionTicks();
                processor.processBlock(audio, midi);
                if (blockObserver)
                    blockObserver(juce::Time::highResolutionTicksToSeconds(juce::Time::getHighResolutionTicks() - blockStartTicks) * 1.0e6, audio);
                if (captureLiveProbe)
                    outputCapture.write(reinterpret_cast<const char*>(audio.getReadPointer(0)), blockSize * sizeof(float));
                if (firstBlock)
                {
                    std::cout << "phase: " << name << " first audio-thread processBlock complete" << std::endl;
                    firstBlock = false;
                }
                // Model an audio device's sample clock. Sleeping a full block
                // after processing adds CPU time to every block and makes the
                // sample clock drift away from the wall-clock sync markers.
                nextBlockMs += blockDurationMs;
                const double waitMs = nextBlockMs - juce::Time::getMillisecondCounterHiRes();
                if (waitMs > 0.0)
                    juce::Thread::sleep((int)std::ceil(waitMs));
            }
        });
    }

    void stopAudio()
    {
        audioRunning.store(false);
        if (audioThread.joinable())
            audioThread.join();
    }

    juce::String name;
    const int blockSize;
    NinjamVst3AudioProcessor processor;
    bool firstTick = true;
    int audioChannels = 2;
    std::atomic<bool> audioRunning { false };
    std::thread audioThread;
    bool captureLiveProbe = false;
    bool referenceTone = false;
    bool sharedChannelTone = false;
    bool realtimePriority = false; // like a DAW's audio thread, so a long wait means a lock and not the scheduler
    bool musicSource = false;
    long long musicSample = 0;
    double clockRate = 1.0; // this client's soundcard speed; not 1 means it drifts against the others
    // Set before startAudio(); called on the audio thread with the block's cost in microseconds.
    std::function<void(double, const juce::AudioBuffer<float>&)> blockObserver;
};

struct RemoteObservation
{
    bool found = false;
    bool bufferCalculated = false;
    bool receiverBufferEmitted = false;
    int receiverBufferMs = -1;
    int intervalSampleCount = 0;
    juce::String refreshEventId;
};

bool waitForPort(int port, int timeoutMs)
{
    const auto deadline = juce::Time::getMillisecondCounterHiRes() + timeoutMs;
    while (juce::Time::getMillisecondCounterHiRes() < deadline)
    {
        juce::StreamingSocket socket;
        if (socket.connect("127.0.0.1", port, 100))
            return true;
        juce::Thread::sleep(20);
    }
    return false;
}

juce::String fetchIntervals(int port)
{
    int statusCode = 0;
    const juce::URL url("http://127.0.0.1:" + juce::String(port) + "/intervals");
    auto response = url.createInputStream(
        juce::URL::InputStreamOptions(juce::URL::ParameterHandling::inAddress)
            .withConnectionTimeoutMs(1000)
            .withStatusCode(&statusCode));
    if (response == nullptr || statusCode != 200)
        return {};
    return response->readEntireStreamAsString();
}

RemoteObservation observeRemotePayload(const juce::String& payload, const juce::String& remoteName)
{
    RemoteObservation result;
    const auto parsed = juce::JSON::parse(payload);
    const auto* entries = parsed.getArray();
    if (entries == nullptr)
        return result;

    const auto wanted = remoteName.trim().toLowerCase();
    for (const auto& entry : *entries)
    {
        auto* object = entry.getDynamicObject();
        if (object == nullptr || object->getProperty("type").toString() != "videoTimecode")
            continue;

        const auto userId = object->getProperty("userId").toString().trim().toLowerCase();
        const auto userKey = object->getProperty("userKey").toString().trim().toLowerCase();
        if (userId != wanted && userKey != wanted)
            continue;

        result.found = true;
        result.bufferCalculated = (bool)object->getProperty("bufferCalculated");
        result.intervalSampleCount = (int)object->getProperty("intervalSampleCount");
        if (object->hasProperty("receiverBufferMs"))
        {
            result.receiverBufferEmitted = true;
            result.receiverBufferMs = (int)object->getProperty("receiverBufferMs");
        }
        if (object->hasProperty("bufferRefreshEventId"))
            result.refreshEventId = object->getProperty("bufferRefreshEventId").toString();
        return result;
    }
    return result;
}

RemoteObservation observeRemote(int helperPort, const juce::String& remoteName)
{
    return observeRemotePayload(fetchIntervals(helperPort), remoteName);
}

void pump(const std::vector<Client*>& clients,
          int durationMs,
          const std::function<void()>& observer = {},
          double observationIntervalMs = 100.0)
{
    const auto deadline = juce::Time::getMillisecondCounterHiRes() + durationMs;
    double nextObservation = 0.0;
    while (juce::Time::getMillisecondCounterHiRes() < deadline)
    {
        for (auto* client : clients)
            client->tick();
        juce::MessageManager::getInstance()->runDispatchLoopUntil(1);

        const auto now = juce::Time::getMillisecondCounterHiRes();
        if (observer && now >= nextObservation)
        {
            observer();
            nextObservation = now + juce::jmax(1.0, observationIntervalMs);
        }
        juce::Thread::sleep(9);
    }
}

bool waitForConnected(const std::vector<Client*>& clients, int timeoutMs)
{
    const auto deadline = juce::Time::getMillisecondCounterHiRes() + timeoutMs;
    while (juce::Time::getMillisecondCounterHiRes() < deadline)
    {
        pump(clients, 50);
        bool allConnected = true;
        for (auto* client : clients)
        {
            auto& ninjamClient = client->processor.getClient();
            allConnected = allConnected
                && ninjamClient.GetStatus() == NJClient::NJC_STATUS_OK
                && ninjamClient.IsAudioRunning() != 0;
        }
        if (allConnected)
            return true;
    }
    return false;
}

int fail(const juce::String& message)
{
    std::cerr << "FAIL: " << message << std::endl;
    return 1;
}

double positiveModulo(double value, double modulus)
{
    const double remainder = std::fmod(value, modulus);
    return remainder < 0.0 ? remainder + modulus : remainder;
}

double circularDistance(double lhs, double rhs, double modulus)
{
    const double wrapped = positiveModulo(lhs - rhs, modulus);
    return juce::jmin(wrapped, modulus - wrapped);
}

// Times processBlock with the same remote user / metronome on each output pair.
int measureMultiOutCpu(int serverPort, int outputPairs, int remoteChannels, bool chords, int soakMinutes)
{
    struct Scenario { const char* name; int userPair; int metronomePair; bool spread; bool softClip; };
    static constexpr Scenario scenarios[] = {
        { "user 1/2, click off",     0, -1, false, false },
        { "user 3/4, click off",     1, -1, false, false },
        { "user 5/6, click off",     2, -1, false, false },
        { "user 1/2, click 1/2",     0,  0, false, false },
        { "user 1/2, click 3/4",     0,  1, false, false },
        { "user 1/2, click 5/6",     0,  2, false, false },
        { "spread (3/4), click off", 1, -1, true,  false },
        { "user 3/4, soft clip",     1, -1, false, true  },
    };
    constexpr int numScenarios = (int)std::size(scenarios);
    struct Stats { std::vector<double> costs; std::array<float, 3> peaks {}; };
    std::array<Stats, numScenarios> stats;
    for (auto& entry : stats)
        entry.costs.reserve(20000);
    std::atomic<int> active { -1 };

    const juce::String host = "127.0.0.1:" + juce::String(serverPort);
    // The processor is far too big for the stack.
    auto alphaOwner = std::make_unique<Client>("alpha");
    auto bravoOwner = std::make_unique<Client>("bravo", outputPairs);
    auto& alpha = *alphaOwner;
    auto& bravo = *bravoOwner;
    alpha.sharedChannelTone = true;
    alpha.processor.setMetronomeMuted(true);
    alpha.processor.setLocalChannelInput(0, 0);
    alpha.processor.setLocalChannelGain(0, 1.0f);
    alpha.processor.setTransmitLocal(true);
    alpha.processor.setNumLocalChannels(remoteChannels);
    for (int channel = 1; channel < remoteChannels; ++channel)
        alpha.processor.setLocalChannelInput(channel, 0);
    bravo.processor.setTransmitLocal(false);
    bravo.processor.setChordDetectionEnabled(chords);
    bravo.blockObserver = [&](double micros, const juce::AudioBuffer<float>& audio)
    {
        const int index = active.load();
        if (index < 0)
            return;
        auto& entry = stats[(size_t)index];
        if (entry.costs.size() < entry.costs.capacity())
            entry.costs.push_back(micros);
        for (int pair = 0; pair < 3 && pair * 2 < audio.getNumChannels(); ++pair)
            entry.peaks[(size_t)pair] = juce::jmax(entry.peaks[(size_t)pair], audio.getMagnitude(pair * 2, 0, blockSize));
    };
    for (auto* client : { &alpha, &bravo })
        client->processor.connectToServer(host, client->name, "testpass");
    if (!waitForConnected({ &alpha, &bravo }, 10000))
        return fail("multi-out clients did not connect");
    alpha.startAudio();
    bravo.startAudio();
    pump({ &alpha, &bravo }, 6000);

    int alphaIndex = -1;
    for (int user = 0; user < bravo.processor.getClient().GetNumUsers(); ++user)
        if (const char* userName = bravo.processor.getClient().GetUserState(user, nullptr, nullptr, nullptr))
            if (juce::String::fromUTF8(userName).startsWithIgnoreCase("alpha"))
                alphaIndex = user;
    if (alphaIndex < 0)
        return fail("bravo does not see alpha");

    if (soakMinutes > 0)
    {
        // Looks for cost that builds up over a session: spread user and click both on 3/4.
        bravo.processor.setSpreadOutputsEnabled(true);
        bravo.processor.setMetronomeOutputChannel(2);
        bravo.processor.setMetronomeVolume(0.5f);
        bravo.processor.setMetronomeMuted(false);
        for (int minute = 1; minute <= soakMinutes; ++minute)
        {
            double tickMax = 0.0;
            active.store(0);
            const auto minuteEnd = juce::Time::getMillisecondCounterHiRes() + 60000.0;
            while (juce::Time::getMillisecondCounterHiRes() < minuteEnd)
            {
                alpha.tick();
                const auto tickStart = juce::Time::getMillisecondCounterHiRes();
                bravo.tick();
                tickMax = juce::jmax(tickMax, juce::Time::getMillisecondCounterHiRes() - tickStart);
                juce::MessageManager::getInstance()->runDispatchLoopUntil(1);
                juce::Thread::sleep(9);
            }
            active.store(-1);
            pump({ &alpha, &bravo }, 50); // let the block in flight finish with the stats
            auto& entry = stats[0];
            std::sort(entry.costs.begin(), entry.costs.end());
            const auto at = [&](double q) { return entry.costs.empty() ? 0.0 : entry.costs[(size_t)(q * (double)(entry.costs.size() - 1))]; };
            std::cout << "minute " << minute << " interval=" << bravo.processor.getIntervalIndex()
                      << " n=" << entry.costs.size() << " p50=" << at(0.5) << " p99=" << at(0.99)
                      << " p99.9=" << at(0.999) << " max=" << at(1.0) << " us, over 1 ms="
                      << std::count_if(entry.costs.begin(), entry.costs.end(), [](double cost) { return cost > 1000.0; })
                      << ", timer max=" << tickMax << " ms, peak 1/2=" << entry.peaks[0] << " 3/4=" << entry.peaks[1] << std::endl;
            entry.costs.clear();
            entry.peaks = {};
        }
        bravo.stopAudio();
        alpha.stopAudio();
        return 0;
    }

    // Interleave the rounds so machine load drifts across every scenario alike.
    for (int round = 0; round < 4; ++round)
    {
        for (int index = 0; index < numScenarios; ++index)
        {
            const auto& scenario = scenarios[index];
            if (juce::jmax(scenario.userPair, scenario.metronomePair) >= outputPairs)
                continue;
            bravo.processor.setSpreadOutputsEnabled(scenario.spread);
            if (!scenario.spread)
                bravo.processor.setUserOutput(alphaIndex, scenario.userPair * 2);
            bravo.processor.setMetronomeOutputChannel(juce::jmax(0, scenario.metronomePair) * 2);
            bravo.processor.setMetronomeVolume(0.5f);
            bravo.processor.setMetronomeMuted(scenario.metronomePair < 0);
            bravo.processor.setSoftLimiterEnabled(scenario.softClip);
            pump({ &alpha, &bravo }, 500);
            active.store(index);
            pump({ &alpha, &bravo }, 5000);
            active.store(-1);
            pump({ &alpha, &bravo }, 50);
        }
    }
    bravo.stopAudio();
    alpha.stopAudio();

    std::cout << "block budget " << blockSize * 1.0e6 / sampleRate << " us; times in us" << std::endl;
    for (int index = 0; index < numScenarios; ++index)
    {
        auto& entry = stats[(size_t)index];
        if (entry.costs.empty())
            continue;
        std::sort(entry.costs.begin(), entry.costs.end());
        const auto at = [&](double q) { return entry.costs.empty() ? 0.0 : entry.costs[(size_t)(q * (double)(entry.costs.size() - 1))]; };
        std::cout << juce::String(scenarios[index].name).paddedRight(' ', 26)
                  << " n=" << entry.costs.size() << " p50=" << at(0.5) << " p90=" << at(0.9)
                  << " p99=" << at(0.99) << " p99.9=" << at(0.999) << " max=" << at(1.0)
                  << " | peak 1/2=" << entry.peaks[0] << " 3/4=" << entry.peaks[1] << " 5/6=" << entry.peaks[2] << std::endl;
    }
    return 0;
}

struct ProcessUsage { double privateMb = 0.0; int handles = 0, gdi = 0, user = 0; };

ProcessUsage readProcessUsage()
{
    ProcessUsage usage;
   #if JUCE_WINDOWS
    PROCESS_MEMORY_COUNTERS_EX counters {};
    counters.cb = sizeof(counters);
    if (GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&counters, sizeof(counters)))
        usage.privateMb = (double)counters.PrivateUsage / (1024.0 * 1024.0);
    DWORD handles = 0;
    if (GetProcessHandleCount(GetCurrentProcess(), &handles))
        usage.handles = (int)handles;
    usage.gdi = (int)GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS);
    usage.user = (int)GetGuiResources(GetCurrentProcess(), GR_USEROBJECTS);
   #endif
    return usage;
}

// CPU time of the calling thread in microseconds, so time lost to other programs is not counted.
double threadCpuMicros()
{
   #if JUCE_WINDOWS
    static const double cyclesPerMicro = []
    {
        const auto ticks = juce::Time::getHighResolutionTicks();
        const auto cycles = __rdtsc();
        juce::Thread::sleep(200);
        return (double)(__rdtsc() - cycles)
            / (juce::Time::highResolutionTicksToSeconds(juce::Time::getHighResolutionTicks() - ticks) * 1.0e6);
    }();
    ULONG64 cycles = 0;
    QueryThreadCycleTime(GetCurrentThread(), &cycles);
    return (double)cycles / cyclesPerMicro;
   #else
    timespec t {};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return (double)t.tv_sec * 1.0e6 + (double)t.tv_nsec * 1.0e-3;
   #endif
}

// Real soundcards run at slightly different speeds, so over a long session each remote
// user's intervals slide against ours. This runs the senders fast or slow enough to pass
// through every alignment in minutes, and reports audio cost and process growth.
int measureClockDrift(int serverPort, int minutes, double driftPercent, int remoteChannels,
                      bool withEditor, int listenerBlock, int senderCount, int reportSeconds)
{
    const juce::String host = "127.0.0.1:" + juce::String(serverPort);
    const char* senderNames[] = { "alpha", "charlie", "delta", "echo", "foxtrot", "golf" };
    std::vector<std::unique_ptr<Client>> senders;
    auto bravoOwner = std::make_unique<Client>("bravo", 16, listenerBlock);
    auto& bravo = *bravoOwner;
    std::vector<Client*> everyone { &bravo };
    for (int index = 0; index < juce::jlimit(1, 6, senderCount); ++index)
    {
        senders.push_back(std::make_unique<Client>(senderNames[index]));
        auto& sender = *senders.back();
        everyone.push_back(&sender);
        sender.clockRate = 1.0 + (index % 2 == 0 ? 1.0 : -1.0) * driftPercent * 0.01 * (1.0 + index * 0.1);
        sender.musicSource = true;
        sender.processor.setMetronomeMuted(true);
        sender.processor.setLocalChannelInput(0, 0);
        sender.processor.setLocalChannelGain(0, 1.0f);
        sender.processor.setTransmitLocal(true);
        if (index == 1)
        {
            sender.processor.setNumLocalChannels(remoteChannels);
            for (int channel = 1; channel < remoteChannels; ++channel)
                sender.processor.setLocalChannelInput(channel, 0);
        }
    }
    bravo.realtimePriority = true;
    bravo.processor.setTransmitLocal(false);
    bravo.processor.setSpreadOutputsEnabled(true);
    bravo.processor.setMetronomeMuted(true);

    struct Window { double maxWait = 0.0, maxCpu = 0.0, sumCpu = 0.0; int blocks = 0, over1ms = 0, over3ms = 0; std::array<float, 3> peaks {}; };
    juce::SpinLock windowLock;
    Window window;
    double lastCpu = 0.0;
    threadCpuMicros(); // calibrate off the audio thread
    bravo.blockObserver = [&](double wallMicros, const juce::AudioBuffer<float>& audio)
    {
        const double cpuNow = threadCpuMicros();
        const double cost = lastCpu > 0.0 ? cpuNow - lastCpu : 0.0; // whole loop turn: block plus a little bookkeeping
        const juce::SpinLock::ScopedLockType lock(windowLock);
        ++window.blocks;
        window.sumCpu += cost;
        window.maxCpu = juce::jmax(window.maxCpu, cost);
        window.maxWait = juce::jmax(window.maxWait, wallMicros - cost);
        window.over1ms += cost > 1000.0 ? 1 : 0;
        window.over3ms += cost > 3000.0 ? 1 : 0;
        for (int pair = 0; pair < 3 && pair * 2 < audio.getNumChannels(); ++pair)
            window.peaks[(size_t)pair] = juce::jmax(window.peaks[(size_t)pair], audio.getMagnitude(pair * 2, 0, audio.getNumSamples()));
        lastCpu = threadCpuMicros();
    };

    for (auto* client : everyone)
        client->processor.connectToServer(host, client->name, "testpass");
    if (!waitForConnected(everyone, 10000))
        return fail("clock drift clients did not connect");
    for (auto* client : everyone)
        client->startAudio();

    std::unique_ptr<juce::AudioProcessorEditor> editor;
    if (withEditor)
    {
        editor.reset(bravo.processor.createEditorIfNeeded());
        if (editor == nullptr)
            return fail("could not open the plugin window");
        editor->addToDesktop(juce::ComponentPeer::windowHasTitleBar);
        editor->setVisible(true);
        bravo.processor.setSpreadOutputsEnabled(true); // the window just loaded its saved setting
    }
    pump(everyone, 15000);
    { const juce::SpinLock::ScopedLockType lock(windowLock); window = {}; }

    double worst = 0.0;
    int totalOver1 = 0, totalOver3 = 0;
    for (int step = 1; step <= minutes * 60 / reportSeconds; ++step)
    {
        pump(everyone, reportSeconds * 1000);
        Window done;
        { const juce::SpinLock::ScopedLockType lock(windowLock); done = window; window = {}; }
        worst = juce::jmax(worst, done.maxCpu);
        totalOver1 += done.over1ms;
        totalOver3 += done.over3ms;
        const auto usage = readProcessUsage();
        std::cout << "t=" << step * reportSeconds << "s blocks=" << done.blocks
                  << " cpuAvg=" << (int)(done.sumCpu / juce::jmax(1, done.blocks)) << " cpuMax=" << (int)done.maxCpu
                  << " maxWait=" << (int)done.maxWait << " us over1ms=" << done.over1ms << " over3ms=" << done.over3ms
                  << " peak3/4=" << done.peaks[1] << " peak5/6=" << done.peaks[2]
                  << " privateMB=" << juce::String(usage.privateMb, 1) << " handles=" << usage.handles
                  << " gdi=" << usage.gdi << " user=" << usage.user << std::endl;
    }
    std::cout << "TOTAL cpuMax=" << (int)worst << " us over1ms=" << totalOver1 << " over3ms=" << totalOver3 << std::endl;
    editor.reset();
    for (auto* client : everyone)
        client->stopAudio();
    return 0;
}

// Two NJ+ clients and one plain NINJAM client on a server without side signals.
int verifySharedChannel(int serverPort, int maxChannels)
{
    const juce::String host = "127.0.0.1:" + juce::String(serverPort);
    struct Seen { std::atomic<int> hiddenChat { 0 }, rawItems { 0 }; } seen;
    NJClient observer;
    const auto observerDir = juce::File::getSpecialLocation(juce::File::tempDirectory)
        .getNonexistentChildFile("ninjamplus-observer", {}, false);
    observerDir.createDirectory();
    observer.SetWorkDir(const_cast<char*>(observerDir.getFullPathName().toRawUTF8()));
    observer.LicenseAgreementCallback = [](void*, const char*) { return 1; };
    observer.ChatMessage_User = &seen;
    observer.ChatMessage_Callback = [](void* user, NJClient*, const char** parms, int count)
    {
        for (int i = 0; i < count; ++i)
            if (parms[i] != nullptr && juce::String::fromUTF8(parms[i]).contains("__NINJAM_VST3_"))
                ++static_cast<Seen*>(user)->hiddenChat;
    };
    observer.IntervalMediaItem_User = &seen;
    observer.IntervalMediaItem_Callback = [](void* user, NJClient*, const char*, int, unsigned int fourcc,
                                             const unsigned char*, const void*, int)
    {
        if ((fourcc & 0xffffffu) == ((unsigned)'N' | (unsigned)'J' << 8 | (unsigned)'S' << 16))
            ++static_cast<Seen*>(user)->rawItems;
    };

    auto alpha = std::make_unique<Client>("alpha");
    auto bravo = std::make_unique<Client>("bravo");
    for (auto* client : { alpha.get(), bravo.get() })
    {
        client->sharedChannelTone = true;
        client->processor.forcePrivateSignalsForIntegrationTest();
        client->processor.setMetronomeMuted(true);
        client->processor.setLocalChannelInput(0, 0);
        client->processor.setVoiceChannelInput(0);
        client->processor.setTransmitLocal(true);
        client->processor.connectToServer(host, client->name, "testpass");
        client->startAudio();
    }
    observer.Connect(host.toRawUTF8(), "charlie", "testpass");
    auto run = [&](int durationMs) { pump({ alpha.get(), bravo.get() }, durationMs, [&] { while (!observer.Run()) {} }, 20.0); };
    auto waitFor = [&](const char* what, const std::function<bool()>& done)
    {
        const auto deadline = juce::Time::getMillisecondCounterHiRes() + 12000.0;
        while (juce::Time::getMillisecondCounterHiRes() < deadline)
        {
            if (done())
            {
                std::cout << "ok: " << what << std::endl;
                return true;
            }
            run(100);
        }
        std::cerr << "FAIL: " << what << std::endl;
        return false;
    };
    auto channelIs = [](NJClient& client, const char* user, int channel, const char* name, int wantedFlags)
    {
        for (int i = 0; i < client.GetNumUsers(); ++i)
        {
            const char* found = client.GetUserState(i);
            if (found == nullptr || !juce::String::fromUTF8(found).startsWith(user))
                continue;
            int flags = 0;
            const char* actual = client.GetUserChannelState(i, channel, nullptr, nullptr, nullptr,
                                                            nullptr, nullptr, nullptr, &flags);
            return name == nullptr ? actual == nullptr
                                   : actual != nullptr && juce::String::fromUTF8(actual) == name && flags == wantedFlags;
        }
        return false;
    };
    auto peak = [](NJClient& client, const char* user, int channel)
    {
        for (int i = 0; i < client.GetNumUsers(); ++i)
            if (const char* found = client.GetUserState(i))
                if (juce::String::fromUTF8(found).startsWith(user))
                    return client.GetUserChannelPeak(i, channel);
        return 0.0f;
    };
    auto alphaMultichannelAtBravo = [&]
    {
        for (const auto& user : bravo->processor.getConnectedUsers())
            if (user.name.startsWith("alpha"))
                return user.isMultiChanPeer;
        return false;
    };
    auto& remote = bravo->processor.getClient();
    const int hidden = NJClient::NJCLIENT_CHANNEL_FLAG_VIDEO_ONLY;
    bool ok = waitForConnected({ alpha.get(), bravo.get() }, 8000);
    ok = ok && waitFor("observer connected", [&] { return observer.GetStatus() == NJClient::NJC_STATUS_OK; });
    ok = ok && waitFor("idle channel 1 is the hidden marker", [&] { return channelIs(observer, "alpha", 1, "", hidden); });
    ok = ok && waitFor("channel 0 flags stay zero for Jamtaba", [&]
        { return observer.GetNumUsers() >= 2 && channelIs(observer, "bravo", 1, "", hidden)
              && (channelIs(observer, "alpha", 0, "Input", 0)
                  || channelIs(observer, "alpha", 0, alpha->processor.getLocalChannelName(0).toRawUTF8(), 0)); });
    if (ok) alpha->processor.setNumLocalChannels(2);
    ok = ok && waitFor("multichannel starts on channel 1", [&] { return channelIs(remote, "alpha", 1, "NJ+ Opus", 0); });
    ok = ok && waitFor("peer learns multichannel through hidden messages", alphaMultichannelAtBravo);
    ok = ok && alpha->processor.startVideoSyncForIntegrationTest() && bravo->processor.startVideoSyncForIntegrationTest();
    ok = ok && waitFor("camera sync tags arrive through hidden messages", [&]
        { return alpha->processor.getAcceptedRemoteSyncMarkersForIntegrationTest() > 0
              && bravo->processor.getAcceptedRemoteSyncMarkersForIntegrationTest() > 0; });
    // Mute the instruments so only the voice input can make a sound.
    auto muteInstruments = [&](bool mute)
    {
        for (int ch = 0; ch < 2; ++ch)
            alpha->processor.setLocalChannelGain(ch, mute ? 0.0f : 1.0f);
    };
    if (ok) alpha->processor.setVoiceChatMode(true);
    if (maxChannels == 2)
    {
        ok = ok && waitFor("voice takes channel 1", [&] { return channelIs(remote, "alpha", 1, "NJ+ Voice", 2); });
        ok = ok && waitFor("peer sees multichannel pause", [&] { return !alphaMultichannelAtBravo(); });
        ok = ok && waitFor("instruments are heard on channel 0", [&] { return peak(remote, "alpha", 0) > 0.001f; });
        muteInstruments(true);
        if (ok) run(3000);
        ok = ok && waitFor("voice is heard on channel 1", [&] { return peak(remote, "alpha", 1) > 0.001f; });
    }
    else
    {
        ok = ok && waitFor("voice uses channel 2", [&] { return channelIs(remote, "alpha", 2, "Voice", 2); });
        ok = ok && waitFor("multichannel keeps channel 1", [&]
            { return channelIs(remote, "alpha", 1, "NJ+ Opus", 0) && alphaMultichannelAtBravo(); });
        muteInstruments(true);
        if (ok) run(3000);
        ok = ok && waitFor("voice is heard on channel 2", [&] { return peak(remote, "alpha", 2) > 0.001f; });
    }
    muteInstruments(false);
    if (ok) alpha->processor.setVoiceChatMode(false);
    ok = ok && waitFor("multichannel resumes after voice", [&]
        { return channelIs(remote, "alpha", 1, "NJ+ Opus", 0) && alphaMultichannelAtBravo()
              && channelIs(remote, "alpha", 2, nullptr, 0); });
    if (ok) alpha->processor.setNumLocalChannels(1);
    if (ok) run(1500);
    std::cout << "observer hidden chat=" << seen.hiddenChat << " raw items=" << seen.rawItems << std::endl;
    ok = ok && seen.hiddenChat == 0 && seen.rawItems == 0;
    observer.Disconnect();
    alpha.reset();
    bravo.reset();
    observerDir.deleteRecursively();
    std::cout << (ok ? "PASS" : "FAIL") << ": shared channel with " << maxChannels << " channels" << std::endl;
    return ok ? 0 : 1;
}

int medianOfLastFive(const std::vector<int>& values)
{
    if (values.empty())
        return -1;

    const auto first = values.size() > 5 ? values.end() - 5 : values.begin();
    std::vector<int> tail(first, values.end());
    std::sort(tail.begin(), tail.end());
    return tail[tail.size() / 2];
}

bool verifyRemoteLatencyJitterFilter(NinjamVst3AudioProcessor& processor)
{
    bool startupOk = true;
    for (const int outlier : { 0, 16000 })
    {
        const auto key = "startup-outlier-" + juce::String(outlier);
        processor.applyRemoteLatencyMeasurementForIntegrationTest(key, outlier);
        processor.applyRemoteLatencyMeasurementForIntegrationTest(key, 800);
        const int firstStable = processor.applyRemoteLatencyMeasurementForIntegrationTest(key, 800);
        if (firstStable != 800)
        {
            std::cerr << "FAIL: first stable buffer retained startup outlier " << outlier
                      << ": expected 800, got " << firstStable << std::endl;
            startupOk = false;
        }
    }
    juce::uint32 state = 57;
    int minimumSettledMs = std::numeric_limits<int>::max();
    int maximumSettledMs = std::numeric_limits<int>::min();
    for (int sample = 0; sample < 100; ++sample)
    {
        state = state * 1664525u + 1013904223u;
        const int jitterMs = (int)((state >> 16) % 81u);
        const int filteredMs = processor.applyRemoteLatencyMeasurementForIntegrationTest("jitter-probe", 1000 - jitterMs);
        if (sample >= 10)
        {
            minimumSettledMs = juce::jmin(minimumSettledMs, filteredMs);
            maximumSettledMs = juce::jmax(maximumSettledMs, filteredMs);
        }
    }

    if (maximumSettledMs - minimumSettledMs > 50)
        return false;

    int shiftedMs = -1;
    for (int sample = 0; sample < 24; ++sample)
        shiftedMs = processor.applyRemoteLatencyMeasurementForIntegrationTest("persistent-shift-probe", sample < 10 ? 800 : 900);
    bool recoveryOk = true;
    const auto checkRecovery = [&](const juce::String& key, int baseline, const std::vector<int>& readings,
                                   int expected, int tolerance)
    {
        for (int i = 0; i < 12; ++i)
            processor.applyRemoteLatencyMeasurementForIntegrationTest(key, baseline);
        int actual = baseline;
        for (const int reading : readings)
            actual = processor.applyRemoteLatencyMeasurementForIntegrationTest(key, reading);
        std::cout << "filter replay " << key << ": " << actual << " ms (expected " << expected << ")" << std::endl;
        if (std::abs(actual - expected) > tolerance)
            recoveryOk = false;
    };
    // Raw GUID delays from the TURN/UDP dynamic-network recovery recording.
    // The audio waveform measured 3826 ms; route smoothing is already included
    // in these inputs. Do not add another long settling tail in this filter.
    checkRecovery("udp-recovery", 4629,
                  { 4629, 4386, 4225, 4096, 4012, 3923, 3932, 3915, 3873, 3849, 3861 }, 3826, 200);
    checkRecovery("step-down", 9000, { 5050, 5080, 5040, 5060, 5055 }, 5053, 50);
    checkRecovery("step-up", 5053, { 9000, 9030, 8990, 9010, 9005 }, 9000, 50);
    // Preserve the nine-reading median's rejection of up to four bad readings.
    checkRecovery("burst-down", 9000, { 5050, 5050, 5050, 5050, 9000, 9000, 9000, 9000, 9000 }, 9000, 0);
    checkRecovery("burst-up", 5053, { 9000, 9000, 9000, 9000, 5053, 5053, 5053, 5053, 5053 }, 5053, 0);
    return startupOk && shiftedMs >= 870 && recoveryOk;
}

juce::String guidString(const unsigned char guid[16])
{
    static constexpr char hex[] = "0123456789abcdef";
    char text[33] {};
    for (int index = 0; index < 16; ++index)
    {
        text[index * 2] = hex[(guid[index] >> 4) & 0x0f];
        text[index * 2 + 1] = hex[guid[index] & 0x0f];
    }
    return juce::String::fromUTF8(text);
}

juce::String currentLocalAudioGuid(Client& client)
{
    unsigned char guid[16] {};
    return client.processor.getClient().GetLocalChannelCurrentGuid(0, guid) ? guidString(guid) : juce::String();
}

juce::String currentRemoteAudioGuid(Client& client, const juce::String& remoteName)
{
    auto& ninjamClient = client.processor.getClient();
    for (int userIndex = 0; userIndex < ninjamClient.GetNumUsers(); ++userIndex)
    {
        const char* name = ninjamClient.GetUserState(userIndex);
        if (name == nullptr || !juce::String::fromUTF8(name).equalsIgnoreCase(remoteName))
            continue;

        unsigned char currentGuid[16] {};
        bool hasCurrent = false;
        if (ninjamClient.GetUserChannelPlaybackGuids(userIndex, 0, currentGuid, &hasCurrent,
                                                     nullptr, nullptr)
            && hasCurrent)
            return guidString(currentGuid);
    }
    return {};
}

struct AudioGuidTimingTracker
{
    void sample(Client& alpha, Client& bravo)
    {
        observeCompletedGuid(alpha, lastAlphaLocalGuid, alphaCompletedAtMs);
        observeCompletedGuid(bravo, lastBravoLocalGuid, bravoCompletedAtMs);
        observePlaybackGuid(alpha, "bravo", bravoCompletedAtMs, alphaMatchedGuids, alphaPlaybackDelayMs);
        observePlaybackGuid(bravo, "alpha", alphaCompletedAtMs, bravoMatchedGuids, bravoPlaybackDelayMs);
    }

    static void observeCompletedGuid(Client& sender, juce::String& previousGuid,
                                     std::map<juce::String, double>& completedAtMs)
    {
        const auto currentGuid = currentLocalAudioGuid(sender);
        if (currentGuid.isEmpty())
            return;
        if (previousGuid.isNotEmpty() && currentGuid != previousGuid)
            completedAtMs[previousGuid] = sender.processor.getLatestIntervalStartMsForIntegrationTest();
        previousGuid = currentGuid;
    }

    static void observePlaybackGuid(Client& receiver, const juce::String& senderName,
                                    const std::map<juce::String, double>& completedAtMs,
                                    std::set<juce::String>& matchedGuids,
                                    std::vector<double>& playbackDelayMs)
    {
        const auto playbackGuid = currentRemoteAudioGuid(receiver, senderName);
        if (playbackGuid.isEmpty() || matchedGuids.find(playbackGuid) != matchedGuids.end())
            return;
        const auto completion = completedAtMs.find(playbackGuid);
        if (completion == completedAtMs.end() || completion->second < 0.0)
            return;
        const double playbackAtMs = receiver.processor.getLatestIntervalStartMsForIntegrationTest();
        if (playbackAtMs >= completion->second)
        {
            playbackDelayMs.push_back(playbackAtMs - completion->second);
            matchedGuids.insert(playbackGuid);
        }
    }

    juce::String lastAlphaLocalGuid;
    juce::String lastBravoLocalGuid;
    std::map<juce::String, double> alphaCompletedAtMs;
    std::map<juce::String, double> bravoCompletedAtMs;
    std::set<juce::String> alphaMatchedGuids;
    std::set<juce::String> bravoMatchedGuids;
    std::vector<double> alphaPlaybackDelayMs;
    std::vector<double> bravoPlaybackDelayMs;
};
}

int main(int argc, char* argv[])
{
    juce::ScopedJuceInitialiser_GUI juceInitialiser;
    std::cout << "phase: initialise" << std::endl;

    if (argc >= 2 && juce::String::fromUTF8(argv[1]) == "--ntp-regression")
    {
        auto processor = std::make_unique<NinjamVst3AudioProcessor>();
        processor->stopTimer();
        processor->setRateAndBufferSizeDetails(48000.0, 480);
        return processor->testNtpPlaybackCorrelationForIntegrationTest() ? 0 : 1;
    }

    if (argc == 2 && juce::String::fromUTF8(argv[1]) == "--filter-only")
    {
        auto processor = std::make_unique<NinjamVst3AudioProcessor>();
        return verifyRemoteLatencyJitterFilter(*processor) ? 0 : fail("latency filter regression");
    }

    if (argc < 2)
        return fail("usage: NINJAMplus_SyncSoakTest <path-to-ninjamsrv> [--near-boundary | --live-vdo [--hotspot] [--bpm=120]]");

    const juce::File serverExecutable(juce::String::fromUTF8(argv[1]));
    if (!serverExecutable.existsAsFile())
        return fail("ninjamsrv executable does not exist: " + serverExecutable.getFullPathName());

    juce::StreamingSocket portReservation;
    if (!portReservation.createListener(0, "127.0.0.1"))
        return fail("could not reserve a local NINJAM port");
    const int serverPort = portReservation.getBoundPort();
    portReservation.close();

    const juce::File tempRoot = juce::File::getSpecialLocation(juce::File::tempDirectory)
        .getNonexistentChildFile("ninjamplus-sync-soak", {}, false);
    if (!tempRoot.createDirectory())
        return fail("could not create temporary test directory");

    const juce::File configFile = tempRoot.getChildFile("soak.cfg");
    const bool liveVdo = argc >= 3 && juce::String::fromUTF8(argv[2]) == "--live-vdo";
    const bool clockDrift = argc >= 3 && juce::String::fromUTF8(argv[2]) == "--clock-drift";
    bool liveHotspot = false;
    int liveBpm = 120;
    int liveDurationSeconds = 900;
    for (int arg = 3; arg < argc; ++arg)
    {
        const auto option = juce::String::fromUTF8(argv[arg]);
        if (option == "--hotspot") liveHotspot = true;
        else if (option.startsWith("--duration-seconds=")) liveDurationSeconds = juce::jlimit(30, 3600, option.fromFirstOccurrenceOf("=", false, false).getIntValue());
        else if (option.startsWith("--bpm=")) liveBpm = juce::jlimit(40, 240, option.fromFirstOccurrenceOf("=", false, false).getIntValue());
    }
    const int sharedChannelTest = argc >= 3 && juce::String::fromUTF8(argv[2]).startsWith("--shared-channel=")
        ? juce::String::fromUTF8(argv[2]).fromFirstOccurrenceOf("=", false, false).getIntValue() : 0;
    const juce::String config =
        "Port " + juce::String(serverPort) + "\n"
        "MaxUsers 8\n"
        "MaxChannels " + juce::String(sharedChannelTest > 0 ? sharedChannelTest : 32) + " 4\n"
        "AnonymousUsers no\n"
        "AllowHiddenUsers yes\n"
        "SetVotingThreshold 50\n"
        "ACL 127.0.0.1/32 allow\n"
        "User alpha testpass *\n"
        "User bravo testpass *\n"
        "User charlie testpass *\n"
        "User delta testpass *\n"
        "User echo testpass *\n"
        "User foxtrot testpass *\n"
        "User golf testpass *\n"
        + (liveVdo || clockDrift ? "DefaultBPM " + juce::String(liveBpm) + "\nDefaultBPI 16\n" : juce::String("DefaultBPM 200\nDefaultBPI 2\n"));
    if (!configFile.replaceWithText(config))
        return fail("could not write local NINJAM server config");

    juce::ChildProcess server;
    juce::StringArray serverArgs { serverExecutable.getFullPathName(), configFile.getFullPathName() };
    if (!server.start(serverArgs, juce::ChildProcess::wantStdOut | juce::ChildProcess::wantStdErr))
        return fail("could not start local NINJAM server");
    if (!waitForPort(serverPort, 5000))
    {
        const auto output = server.readAllProcessOutput();
        server.kill();
        return fail("local NINJAM server did not listen: " + output);
    }
    std::cout << "phase: server listening on " << serverPort << std::endl;

    if (sharedChannelTest > 0)
    {
        const int sharedResult = verifySharedChannel(serverPort, sharedChannelTest);
        server.kill();
        tempRoot.deleteRecursively();
        return sharedResult;
    }

    if (argc >= 3 && juce::String::fromUTF8(argv[2]) == "--multi-out-cpu")
    {
        int outputPairs = 16, remoteChannels = 1, soakMinutes = 0;
        bool chords = false;
        for (int arg = 3; arg < argc; ++arg)
        {
            const auto option = juce::String::fromUTF8(argv[arg]);
            const int value = option.fromFirstOccurrenceOf("=", false, false).getIntValue();
            if (option.startsWith("--output-pairs=")) outputPairs = juce::jlimit(1, 16, value);
            else if (option.startsWith("--remote-channels=")) remoteChannels = juce::jlimit(1, 8, value);
            else if (option.startsWith("--minutes=")) soakMinutes = juce::jlimit(1, 600, value);
            else if (option == "--chords") chords = true;
        }
        const int cpuResult = measureMultiOutCpu(serverPort, outputPairs, remoteChannels, chords, soakMinutes);
        server.kill();
        tempRoot.deleteRecursively();
        return cpuResult;
    }

    if (clockDrift)
    {
        int minutes = 10, remoteChannels = 4;
        double driftPercent = 1.0;
        bool withEditor = false;
        int listenerBlock = 128, senderCount = 2, reportSeconds = 10;
        for (int arg = 3; arg < argc; ++arg)
        {
            const auto option = juce::String::fromUTF8(argv[arg]);
            const auto value = option.fromFirstOccurrenceOf("=", false, false);
            if (option.startsWith("--minutes=")) minutes = juce::jlimit(1, 600, value.getIntValue());
            else if (option.startsWith("--drift-percent=")) driftPercent = juce::jlimit(0.0, 10.0, value.getDoubleValue());
            else if (option.startsWith("--remote-channels=")) remoteChannels = juce::jlimit(1, 8, value.getIntValue());
            else if (option.startsWith("--block=")) listenerBlock = juce::jlimit(32, 2048, value.getIntValue());
            else if (option.startsWith("--senders=")) senderCount = juce::jlimit(1, 6, value.getIntValue());
            else if (option.startsWith("--report-seconds=")) reportSeconds = juce::jlimit(5, 60, value.getIntValue());
            else if (option == "--editor") withEditor = true;
        }
        const int driftResult = measureClockDrift(serverPort, minutes, driftPercent, remoteChannels, withEditor,
                                                  listenerBlock, senderCount, reportSeconds);
        server.kill();
        tempRoot.deleteRecursively();
        return driftResult;
    }

    if (argc >= 5 && juce::String::fromUTF8(argv[2]) == "--reference-public")
    {
        Client reference("anonymous:SteveReference");
        reference.referenceTone = true;
        reference.processor.setMobileHotspotModeEnabled(true);
        reference.processor.setMetronomeMuted(true);
        reference.processor.setLocalMonitorEnabled(false);
        reference.processor.setLocalChannelInput(0, 0);
        reference.processor.setLocalChannelGain(0, 1.0f);
        reference.processor.setTransmitLocal(true);
        // This explicit diagnostic mode has no editor in which to show the
        // already-authorized room's license prompt. Print it to the operator.
        reference.processor.getClient().LicenseAgreementCallback = [](void*, const char* license) -> int
        {
            std::cout << "REFERENCE server license: " << (license != nullptr ? license : "") << std::endl;
            return 1;
        };
        reference.processor.getClient().LicenseAgreement_User = nullptr;
        reference.startAudio();
        reference.processor.connectToServer(juce::String::fromUTF8(argv[3]), reference.name, {});
        if (!waitForConnected({ &reference }, 60000))
        {
            server.kill();
            return fail("reference client did not connect: " + juce::String(reference.processor.getClient().GetErrorStr()));
        }
        reference.processor.launchVideoSession(juce::String::fromUTF8(argv[4]));
        const auto stop = juce::File::getCurrentWorkingDirectory().getChildFile("test-results/reference-stop");
        stop.deleteFile();
        const auto status = juce::File::getCurrentWorkingDirectory().getChildFile("test-results/reference-status.json");
        const auto deadline = juce::Time::getMillisecondCounterHiRes() + 600000.0;
        std::cout << "REFERENCE: generated 100ms tone every five seconds; no microphone; port="
                  << reference.processor.getVideoHelperPortForIntegrationTest() << std::endl;
        while (!stop.existsAsFile() && juce::Time::getMillisecondCounterHiRes() < deadline)
        {
            pump({ &reference }, 250);
            status.replaceWithText(juce::JSON::toString(reference.processor.getSyncDiagnosticState()));
        }
        reference.stopAudio();
        reference.processor.disconnectFromServer();
        server.kill();
        return 0;
    }

    if (liveVdo)
    {
        const juce::String room = "njplusbern" + juce::String(juce::Time::currentTimeMillis());
        const auto stopFile = juce::File::getCurrentWorkingDirectory().getChildFile("test-results/live-stop");
        stopFile.deleteFile();
        const auto bpmFile = juce::File::getCurrentWorkingDirectory().getChildFile("test-results/live-bpm");
        bpmFile.deleteFile();
        const auto bpiFile = juce::File::getCurrentWorkingDirectory().getChildFile("test-results/live-bpi");
        bpiFile.deleteFile();
        auto alphaOwner = std::make_unique<Client>("alpha");
        auto bravoOwner = std::make_unique<Client>("bravo");
        auto& alpha = *alphaOwner;
        auto& bravo = *bravoOwner;
        int liveResult = 0;
        for (auto* client : { &alpha, &bravo })
        {
            client->captureLiveProbe = true;
            client->processor.setMobileHotspotModeEnabled(liveHotspot);
            client->processor.setMetronomeMuted(true);
            client->processor.setLocalMonitorEnabled(false);
            client->processor.setLocalChannelInput(0, 0);
            client->processor.setLocalChannelGain(0, 1.0f);
            client->processor.setTransmitLocal(true);
            client->startAudio();
            client->processor.connectToServer("127.0.0.1:" + juce::String(serverPort), client->name, "testpass");
            if (!waitForConnected({ &alpha, &bravo }, 100))
                pump({ &alpha, &bravo }, 500);
        }
        if (!waitForConnected({ &alpha, &bravo }, 5000))
            liveResult = fail("live clients did not connect");
        if (liveResult == 0)
        {
            alpha.processor.launchVideoSession(room);
            pump({ &alpha, &bravo }, 1500);
            bravo.processor.launchVideoSession(room);
            std::cout << "LIVE room=" << room
                      << " hotspot=" << liveHotspot << " bpm=" << liveBpm
                      << " alphaPort=" << alpha.processor.getVideoHelperPortForIntegrationTest()
                      << " bravoPort=" << bravo.processor.getVideoHelperPortForIntegrationTest() << std::endl;
            const auto deadline = juce::Time::getMillisecondCounterHiRes() + liveDurationSeconds * 1000.0;
            const auto diagnosticsFile = juce::File::getCurrentWorkingDirectory().getChildFile("test-results/live-native-diagnostics.jsonl");
            diagnosticsFile.replaceWithText({});
            double nextDiagnostics = 0.0;
            while (!stopFile.existsAsFile() && juce::Time::getMillisecondCounterHiRes() < deadline)
            {
                const auto diagnosticNow = juce::Time::getMillisecondCounterHiRes();
                if (diagnosticNow >= nextDiagnostics)
                {
                    nextDiagnostics = diagnosticNow + 1000.0;
                    juce::DynamicObject::Ptr snapshot = new juce::DynamicObject();
                    snapshot->setProperty("at", juce::Time::currentTimeMillis());
                    snapshot->setProperty("alpha", alpha.processor.getSyncDiagnosticState());
                    snapshot->setProperty("bravo", bravo.processor.getSyncDiagnosticState());
                    diagnosticsFile.appendText(juce::JSON::toString(juce::var(snapshot.get()), true) + "\n");
                }
                if (bpmFile.existsAsFile())
                {
                    const int requestedBpm = bpmFile.loadFileAsString().trim().getIntValue();
                    bpmFile.deleteFile();
                    if (requestedBpm >= 40 && requestedBpm <= 240)
                    {
                        alpha.processor.sendChatMessage("!vote bpm " + juce::String(requestedBpm));
                        bravo.processor.sendChatMessage("!vote bpm " + juce::String(requestedBpm));
                        std::cout << "LIVE requested bpm=" << requestedBpm << std::endl;
                    }
                }
                if (bpiFile.existsAsFile())
                {
                    const int requestedBpi = bpiFile.loadFileAsString().trim().getIntValue();
                    bpiFile.deleteFile();
                    if (requestedBpi >= 1 && requestedBpi <= 64)
                    {
                        alpha.processor.sendChatMessage("!vote bpi " + juce::String(requestedBpi));
                        bravo.processor.sendChatMessage("!vote bpi " + juce::String(requestedBpi));
                        std::cout << "LIVE requested bpi=" << requestedBpi << std::endl;
                    }
                }
                pump({ &alpha, &bravo }, 100);
            }
        }
        alpha.stopAudio();
        bravo.stopAudio();
        server.kill();
        tempRoot.deleteRecursively();
        return liveResult;
    }

    int result = 0;
    {
        auto alpha = std::make_unique<Client>("alpha");
        std::cout << "phase: alpha processor created" << std::endl;
        const bool filterOk = verifyRemoteLatencyJitterFilter(alpha->processor);
        alpha->processor.setMobileHotspotModeEnabled(true);
        alpha->processor.connectToServer("127.0.0.1:" + juce::String(serverPort), "alpha", "testpass");
        std::cout << "phase: alpha connecting" << std::endl;
        if (result == 0 && !waitForConnected({ alpha.get() }, 5000))
            result = fail("alpha did not connect");
        if (result == 0 && !alpha->processor.startVideoSyncForIntegrationTest())
            result = fail("alpha loopback video helper did not start");
        if (alpha->processor.getClient().GetStatus() == NJClient::NJC_STATUS_OK)
        {
            if (!alpha->processor.verifyLateAudioGuidForIntegrationTest())
                result = fail("late audio GUID was lost or replaced by an unverified playback estimate");
            const int shortPhase = alpha->processor.measurePendingIntervalForIntegrationTest(250, false, false);
            const int waitingForAudio = alpha->processor.measurePendingIntervalForIntegrationTest(1250, true, false);
            const int matchedAudio = alpha->processor.measurePendingIntervalForIntegrationTest(250, true, true);
            const int missingAudioTimeout = alpha->processor.measurePendingIntervalForIntegrationTest(3500, true, false);
            const int boundaryGuard = alpha->processor.measurePendingIntervalForIntegrationTest(50, false, false);
            const int lateGuidPending = alpha->processor.measurePendingIntervalForIntegrationTest(3990, true, false);
            const int lateGuidMatched = alpha->processor.measurePendingIntervalForIntegrationTest(3990, true, true);
            if (lateGuidPending != -1 || lateGuidMatched != 5990)
                result = fail("late GUID must stay unmeasured until actual playback establishes 5990 ms");
            if (shortPhase < 2240 || shortPhase > 2300)
                result = fail("fallback buffer did not include the recording interval plus the valid short playback phase");
            if (waitingForAudio != -1)
                result = fail("first audio GUID marker was consumed before its playback boundary existed");
            if (matchedAudio != 2250)
                result = fail("audio GUID buffer measured from recording completion instead of capture start");
            if (missingAudioTimeout != -1)
                result = fail("missing audio GUID produced an unverified beat-fallback estimate");
            if (boundaryGuard != -1)
                result = fail("fallback lost its near-boundary guard");
            if (result == 0)
                std::cout << "PASS: startup phase, audio GUID matching, timeout, and boundary regressions" << std::endl;
        }
        std::cout << "phase: alpha helper port=" << alpha->processor.getVideoHelperPortForIntegrationTest() << std::endl;
        if (!filterOk)
            result = fail("remote latency filter failed startup, jitter, or persistent-shift regression");
        else
            std::cout << "PASS: startup outliers, jitter, and persistent-shift regressions" << std::endl;
        if (result == 0)
        {
            std::cout << "phase: alpha connected" << std::endl;
            alpha->startAudio();
        }

        // Let alpha's local absolute interval counter get well ahead of a later joiner.
        if (result == 0)
            pump({ alpha.get() }, 4200);
        if (result == 0)
            std::cout << "phase: alpha stagger complete" << std::endl;
        const int alphaBeforeJoin = alpha->processor.getIntervalIndex();
        if (result == 0 && alphaBeforeJoin < 5)
            result = fail("alpha did not advance enough intervals before staggered join");

        auto bravo = std::make_unique<Client>("bravo");
        std::cout << "phase: bravo processor created" << std::endl;
        // Put one side-signal path just across the receiver's nearby interval
        // boundary while leaving the audio path untouched.
        alpha->processor.setIntervalSyncTagArrivalOffsetForIntegrationTest(50);
        bravo->processor.setMobileHotspotModeEnabled(true);
        bravo->processor.connectToServer("127.0.0.1:" + juce::String(serverPort), "bravo", "testpass");
        std::cout << "phase: bravo connecting" << std::endl;
        if (result == 0 && !waitForConnected({ alpha.get(), bravo.get() }, 5000))
            result = fail("bravo did not connect");
        if (result == 0 && !bravo->processor.startVideoSyncForIntegrationTest())
            result = fail("bravo loopback video helper did not start");
        std::cout << "phase: bravo helper port=" << bravo->processor.getVideoHelperPortForIntegrationTest() << std::endl;
        if (result == 0)
        {
            std::cout << "phase: bravo connected" << std::endl;
            if (argc >= 3 && juce::String::fromUTF8(argv[2]) == "--near-boundary")
            {
                const double deadline = juce::Time::getMillisecondCounterHiRes() + 2000.0;
                while (alpha->processor.getIntervalProgress() < 0.94f
                       || alpha->processor.getIntervalProgress() > 0.98f)
                {
                    if (juce::Time::getMillisecondCounterHiRes() >= deadline)
                    {
                        result = fail("could not align the staggered join near alpha's boundary");
                        break;
                    }
                    pump({ alpha.get(), bravo.get() }, 1);
                }
                std::cout << "phase: near-boundary join at " << alpha->processor.getIntervalProgress() << std::endl;
            }
            if (result == 0)
                bravo->startAudio();
        }

        AudioGuidTimingTracker audioGuidTiming;
        if (result == 0)
        {
            std::cout << "phase: staggered soak" << std::endl;
            pump({ alpha.get(), bravo.get() }, 5200, [&]
            {
                audioGuidTiming.sample(*alpha, *bravo);
            }, 10.0);
        }

        int stableAlphaSnapshots = 0;
        int stableAlphaSnapshotsWithBuffer = 0;
        bool stableAlphaRefreshExpired = true;
        std::map<juce::String, double> refreshFirstObservedAt;
        juce::String lastStableAlphaPayload;
        std::vector<int> alphaBufferSamples;
        std::vector<int> bravoBufferSamples;
        double nextStableHelperPollMs = 0.0;
        if (result == 0)
        {
            // Model the real helper's HTTP polling, including a background-tab
            // cadence that can be slower than the native 500 ms payload writes.
            // Each response is a complete snapshot: a helper opening or reloading
            // after the initial refresh event must still recover the stable buffer.
            pump({ alpha.get(), bravo.get() }, 5200, [&]
            {
                audioGuidTiming.sample(*alpha, *bravo);
                // GUID changes must be observed faster than the 600 ms test
                // interval. Sampling them only at the background helper's
                // 1000 ms cadence can assign completion to a later interval.
                const double now = juce::Time::getMillisecondCounterHiRes();
                if (now < nextStableHelperPollMs)
                    return;
                nextStableHelperPollMs = now + 1000.0;
                const auto payload = fetchIntervals(alpha->processor.getVideoHelperPortForIntegrationTest());
                const auto alphaObservation = observeRemotePayload(payload, "bravo");
                if (alphaObservation.found && alphaObservation.bufferCalculated && alphaObservation.receiverBufferEmitted)
                    alphaBufferSamples.push_back(alphaObservation.receiverBufferMs);
                const auto bravoObservation = observeRemote(bravo->processor.getVideoHelperPortForIntegrationTest(), "alpha");
                const auto diagnostics = alpha->processor.getSyncDiagnosticState();
                const auto measurements = diagnostics.getProperty("measurements", juce::var());
                if (const auto* entries = measurements.getArray())
                    for (const auto& entry : *entries)
                        if (entry.getProperty("userKey", juce::var()).toString().startsWith("bravo"))
                            std::cout << "alpha playback evidence: " << juce::JSON::toString(entry, true) << std::endl;
                if (bravoObservation.found && bravoObservation.bufferCalculated && bravoObservation.receiverBufferEmitted)
                    bravoBufferSamples.push_back(bravoObservation.receiverBufferMs);
                if (payload != lastStableAlphaPayload)
                {
                    lastStableAlphaPayload = payload;
                    const auto& observation = alphaObservation;
                    if (observation.found && observation.bufferCalculated)
                    {
                        ++stableAlphaSnapshots;
                        if (observation.receiverBufferEmitted)
                            ++stableAlphaSnapshotsWithBuffer;
                        if (observation.refreshEventId.isNotEmpty())
                        {
                            // A newly confirmed delay can legitimately refresh
                            // during settling. Reject a retained event identity,
                            // rather than assuming no new events can occur.
                            const double now = juce::Time::getMillisecondCounterHiRes();
                            const auto first = refreshFirstObservedAt.emplace(observation.refreshEventId, now);
                            if (now - first.first->second > 2500.0)
                                stableAlphaRefreshExpired = false;
                        }
                    }
                }
            }, 10.0);
        }
        std::cout << "phase: staggered soak complete" << std::endl;

        const auto alphaSeesBravo = observeRemote(alpha->processor.getVideoHelperPortForIntegrationTest(), "bravo");
        const auto bravoSeesAlpha = observeRemote(bravo->processor.getVideoHelperPortForIntegrationTest(), "alpha");
        const int stableAlphaBufferMs = medianOfLastFive(alphaBufferSamples);
        const int stableBravoBufferMs = medianOfLastFive(bravoBufferSamples);
        const int alphaReceivedMarkers = alpha->processor.getReceivedRemoteSyncMarkersForIntegrationTest();
        const int alphaAcceptedMarkers = alpha->processor.getAcceptedRemoteSyncMarkersForIntegrationTest();
        const int bravoReceivedMarkers = bravo->processor.getReceivedRemoteSyncMarkersForIntegrationTest();
        const int bravoAcceptedMarkers = bravo->processor.getAcceptedRemoteSyncMarkersForIntegrationTest();
        const double intervalDurationMs = (60.0 / juce::jmax(1.0f, alpha->processor.getBPM()))
            * (double)juce::jmax(1, alpha->processor.getBPI()) * 1000.0;
        const double alphaIntervalStartMs = alpha->processor.getLatestIntervalStartMsForIntegrationTest();
        const double bravoIntervalStartMs = bravo->processor.getLatestIntervalStartMsForIntegrationTest();
        const double expectedAlphaBufferMs = intervalDurationMs + positiveModulo(alphaIntervalStartMs - bravoIntervalStartMs, intervalDurationMs);
        const double expectedBravoBufferMs = intervalDurationMs + positiveModulo(bravoIntervalStartMs - alphaIntervalStartMs, intervalDurationMs);
        std::cout << "staggered join: alpha interval=" << alpha->processor.getIntervalIndex()
                  << " bravo interval=" << bravo->processor.getIntervalIndex()
                  << " alpha->bravo buffer=" << stableAlphaBufferMs
                  << " calculated=" << alphaSeesBravo.bufferCalculated
                  << " samples=" << alphaSeesBravo.intervalSampleCount
                  << " bravo->alpha buffer=" << stableBravoBufferMs
                  << " calculated=" << bravoSeesAlpha.bufferCalculated
                  << " samples=" << bravoSeesAlpha.intervalSampleCount
                  << " expected buffers=" << (int)std::llround(expectedAlphaBufferMs)
                  << "/" << (int)std::llround(expectedBravoBufferMs)
                  << " markers alpha=" << alphaAcceptedMarkers << "/" << alphaReceivedMarkers
                  << " bravo=" << bravoAcceptedMarkers << "/" << bravoReceivedMarkers << std::endl;
        if (!audioGuidTiming.alphaPlaybackDelayMs.empty() || !audioGuidTiming.bravoPlaybackDelayMs.empty())
        {
            const double alphaGuidDelay = audioGuidTiming.alphaPlaybackDelayMs.empty()
                ? -1.0 : audioGuidTiming.alphaPlaybackDelayMs.back();
            const double bravoGuidDelay = audioGuidTiming.bravoPlaybackDelayMs.empty()
                ? -1.0 : audioGuidTiming.bravoPlaybackDelayMs.back();
            std::cout << "audio GUID playback delays alpha=" << alphaGuidDelay
                      << " bravo=" << bravoGuidDelay
                      << " samples=" << audioGuidTiming.alphaPlaybackDelayMs.size()
                      << "/" << audioGuidTiming.bravoPlaybackDelayMs.size() << std::endl;
        }

        if (result == 0 && (!alphaSeesBravo.found || !bravoSeesAlpha.found))
            result = fail("both clients were not present in each other's real helper payload");
        if (result == 0 && !alphaSeesBravo.bufferCalculated)
            result = fail("older alpha rejected later-joining bravo's sync tags");
        if (result == 0 && !bravoSeesAlpha.bufferCalculated)
            result = fail("later-joining bravo did not calculate alpha's buffer");
        // NTP uses a single exact GUID match, not the legacy averaging counter.
        if (result == 0 && (audioGuidTiming.alphaPlaybackDelayMs.size() < 8
                            || audioGuidTiming.bravoPlaybackDelayMs.size() < 8))
            result = fail("both directions did not observe at least eight audio GUID playback matches");
        constexpr double loopbackPhaseToleranceMs = 85.0;
        if (result == 0
            && (alphaIntervalStartMs < 0.0 || bravoIntervalStartMs < 0.0
                || stableAlphaBufferMs < 0 || stableBravoBufferMs < 0
                || circularDistance((double)stableAlphaBufferMs, expectedAlphaBufferMs, intervalDurationMs) > loopbackPhaseToleranceMs
                || circularDistance((double)stableBravoBufferMs, expectedBravoBufferMs, intervalDurationMs) > loopbackPhaseToleranceMs))
            result = fail("computed receiver buffers did not match the two clients' measured interval phase");
        if (result == 0 && audioGuidTiming.alphaPlaybackDelayMs.empty())
            result = fail("did not observe bravo's audio GUID entering alpha playback");
        if (result == 0
            && std::abs((double)stableAlphaBufferMs - (intervalDurationMs + audioGuidTiming.alphaPlaybackDelayMs.back())) > 120.0)
            result = fail("receiver buffer did not include recording duration before actual audio GUID playback");
        if (result == 0 && audioGuidTiming.bravoPlaybackDelayMs.empty())
            result = fail("did not observe alpha's audio GUID entering bravo playback");
        if (result == 0
            && std::abs((double)stableBravoBufferMs - (intervalDurationMs + audioGuidTiming.bravoPlaybackDelayMs.back())) > 120.0)
            result = fail("bravo receiver buffer did not match absolute audio GUID playback timing");

        // Mobile-hotspot mode sends the primary tag plus +150 ms and +300 ms
        // retransmissions. More than ten accepted markers proves the long soak;
        // receiving more than we accept proves duplicate/late copies were tested.
        if (result == 0 && (alphaAcceptedMarkers < 10 || bravoAcceptedMarkers < 10
                            || alphaReceivedMarkers <= alphaAcceptedMarkers
                            || bravoReceivedMarkers <= bravoAcceptedMarkers))
            result = fail("late/duplicate interval tags were not exercised or deduplicated");

        if (result == 0 && stableAlphaSnapshots < 2)
            result = fail("stable helper snapshots were not observed at the throttled polling cadence");
        if (result == 0 && stableAlphaSnapshotsWithBuffer != stableAlphaSnapshots)
            result = fail("a helper opening or reloading after the refresh event missed the stable receiver buffer ("
                          + juce::String(stableAlphaSnapshotsWithBuffer) + "/"
                          + juce::String(stableAlphaSnapshots) + " snapshots carried it)");
        if (result == 0 && !stableAlphaRefreshExpired)
            result = fail("the one-shot buffer refresh event remained in stable helper snapshots");

        if (result == 0)
        {
            alpha->processor.requestVideoBufferRefreshForIntegrationTest();
            // Skip the first nominal 500 ms poll. The same event must still be
            // present for the next poll, then expire without requiring an ACK.
            pump({ alpha.get(), bravo.get() }, 700);
            const auto retainedRefresh = observeRemote(alpha->processor.getVideoHelperPortForIntegrationTest(), "bravo");
            if (retainedRefresh.intervalSampleCount < alphaSeesBravo.intervalSampleCount
                || !retainedRefresh.bufferCalculated
                || retainedRefresh.receiverBufferMs != alphaSeesBravo.receiverBufferMs)
                result = fail("helper refresh discarded established native sync measurements");
            if (retainedRefresh.refreshEventId.isEmpty())
                result = fail("a skipped helper poll lost the buffer refresh event");
            if (result == 0)
            {
                pump({ alpha.get(), bravo.get() }, 500);
                const auto duplicateRefresh = observeRemote(alpha->processor.getVideoHelperPortForIntegrationTest(), "bravo");
                if (duplicateRefresh.refreshEventId != retainedRefresh.refreshEventId)
                    result = fail("the retained buffer refresh event changed identity between helper polls");
            }
            if (result == 0)
            {
                // Expiry is 1500 ms, but HTTP serves a cached snapshot refreshed
                // every 500 ms. Allow that publication cycle before asserting.
                pump({ alpha.get(), bravo.get() }, 1000);
                const auto expiredRefresh = observeRemote(alpha->processor.getVideoHelperPortForIntegrationTest(), "bravo");
                if (expiredRefresh.refreshEventId.isNotEmpty())
                    result = fail("the retained buffer refresh event did not expire");
            }
        }

        const auto bravoSessionBeforeReconnect = bravo->processor.getIntervalSyncSessionIdForIntegrationTest();
        const int alphaAcceptedBeforeReconnect = alpha->processor.getAcceptedRemoteSyncMarkersForIntegrationTest();
        if (result == 0)
        {
            const int portBeforeReconnect = bravo->processor.getVideoHelperPortForIntegrationTest();
            bravo->processor.disconnectFromServer();
            // Rejoin before alpha's 350 ms roster prune. The sender's absolute
            // counter restarts at zero, so acceptance must follow peer lifecycle
            // rather than waiting for a periodic stale-user cleanup.
            pump({ alpha.get(), bravo.get() }, 150);
            bravo->processor.connectToServer("127.0.0.1:" + juce::String(serverPort), "bravo", "testpass");
            if (!waitForConnected({ alpha.get(), bravo.get() }, 5000))
                result = fail("bravo did not reconnect");
            // An open browser page keeps polling this port, so sync must return by itself.
            if (result == 0 && bravo->processor.getVideoHelperPortForIntegrationTest() != portBeforeReconnect)
                result = fail("bravo's camera sync did not resume on the same port after reconnect");
        }
        if (result == 0)
            pump({ alpha.get(), bravo.get() }, 5200);
        if (result == 0
            && !observeRemote(bravo->processor.getVideoHelperPortForIntegrationTest(), "alpha").bufferCalculated)
            result = fail("bravo's resumed camera sync did not measure alpha");

        const auto alphaAfterReconnect = observeRemote(alpha->processor.getVideoHelperPortForIntegrationTest(), "bravo");
        if (result == 0 && !alphaAfterReconnect.bufferCalculated)
            result = fail("alpha did not reacquire bravo's buffer after a sub-prune reconnect reset its local interval counter");
        if (result == 0
            && alpha->processor.getAcceptedRemoteSyncMarkersForIntegrationTest() <= alphaAcceptedBeforeReconnect)
            result = fail("alpha retained a stale buffer but accepted no sync markers after bravo's sub-prune reconnect");

        const auto bravoSessionAfterReconnect = bravo->processor.getIntervalSyncSessionIdForIntegrationTest();
        if (result == 0
            && (bravoSessionBeforeReconnect.isEmpty()
                || bravoSessionAfterReconnect.isEmpty()
                || bravoSessionBeforeReconnect == bravoSessionAfterReconnect))
            result = fail("bravo did not create a distinct sync session identity after reconnect");

        if (result == 0)
        {
            const int acceptedBeforeRetiredMarker = alpha->processor.getAcceptedRemoteSyncMarkersForIntegrationTest();
            juce::DynamicObject::Ptr staleTag = new juce::DynamicObject();
            staleTag->setProperty("type", "intervalSyncTag");
            staleTag->setProperty("userId", "bravo");
            staleTag->setProperty("syncSessionId", bravoSessionBeforeReconnect);
            staleTag->setProperty("intervalIndex", 1000000);
            staleTag->setProperty("intervalAbsolute", 1000000);
            staleTag->setProperty("bpi", juce::jmax(1, alpha->processor.getBPI()));
            staleTag->setProperty("beatIndex", 0);
            staleTag->setProperty("sendOffsetMs", 0.0);
            alpha->processor.injectIntervalSyncTagForIntegrationTest(
                "bravo",
                juce::JSON::toString(juce::var(staleTag.get())));
            if (alpha->processor.getAcceptedRemoteSyncMarkersForIntegrationTest() != acceptedBeforeRetiredMarker)
                result = fail("alpha accepted a delayed marker from bravo's retired sync session");
        }
        if (result == 0)
        {
            // The open page is labelled with the old name, so it must be reopened.
            bravo->processor.disconnectFromServer();
            pump({ alpha.get(), bravo.get() }, 500);
            bravo->processor.connectToServer("127.0.0.1:" + juce::String(serverPort), "charlie", "testpass");
            if (!waitForConnected({ alpha.get(), bravo.get() }, 5000))
                result = fail("bravo did not reconnect under another name");
            else if (bravo->processor.getVideoHelperPortForIntegrationTest() != 0)
                result = fail("camera sync resumed for a page that belongs to another name");
        }
    }

    server.kill();
    tempRoot.deleteRecursively();

    if (result == 0)
        std::cout << "PASS: two-client stagger/reconnect sync soak" << std::endl;
    return result;
}
