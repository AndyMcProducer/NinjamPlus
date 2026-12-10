#include "SessionRecorder.h"

#include <cstdio>
#include <cstring>

namespace
{
    constexpr int dataBlockFrames = 1024;
    constexpr int silenceBlockFrames = 16384;
    constexpr int ringSeconds = 2;

    void copyKey(char* dest, int destSize, const char* userName, int userIndex)
    {
        if (userName != nullptr && userName[0] != 0)
        {
            std::strncpy(dest, userName, (size_t)destSize - 1);
            dest[destSize - 1] = 0;
        }
        else
        {
            std::snprintf(dest, (size_t)destSize, "User_%d", userIndex);
        }
    }
}

SessionRecorder::SessionRecorder()
{
}

SessionRecorder::~SessionRecorder()
{
    stopRecording();
    if (writerThread.joinable())
        writerThread.join();
}

bool SessionRecorder::startRecording(const juce::File& folder,
                                     double sr,
                                     int numLocalCh,
                                     bool localAsStereoMix)
{
    if (recording.load() || starting.load())
        return false;

    if (writerThread.joinable())
    {
        writerShouldExit = true;
        writerThread.join();
        writerShouldExit = false;
    }

    // Clean up any leftover tracks from a previous session (audio thread no
    // longer sees them: recording is false and the pointers were cleared).
    clearTrackPointers();
    for (auto& t : tracks)
        cleanupTrack(*t);
    tracks.clear();
    for (auto& r : requests)
        r.state.store(0, std::memory_order_relaxed);

    outputFolder = folder;
    sampleRate = sr;
    pendingNumLocalCh = numLocalCh;
    pendingLocalStereoMix = localAsStereoMix;
    timelinePosition.store(0, std::memory_order_relaxed);

    starting = true;
    initFailed = false;
    recording = false;
    finishing = false;
    flushProgress = 0.0f;
    writerShouldExit = false;

    writerThread = std::thread(&SessionRecorder::writerThreadFunc, this);

    return true;
}

void SessionRecorder::clearTrackPointers()
{
    masterTrack.store(nullptr, std::memory_order_release);
    localMixTrack.store(nullptr, std::memory_order_release);
    for (auto& p : localTracks)
        p.store(nullptr, std::memory_order_release);
    for (auto& p : remoteTracks)
        p.store(nullptr, std::memory_order_release);
}

SessionRecorder::Track* SessionRecorder::createTrack(const juce::String& name, int numChannels)
{
    auto t = std::make_unique<Track>();
    t->numChannels = juce::jlimit(1, 16, numChannels);
    t->name = name;
    t->ringCapacity = static_cast<int>(sampleRate * ringSeconds);
    t->ringBuffer.resize((size_t)t->ringCapacity * (size_t)t->numChannels, 0.0f);
    t->writeBuffer.setSize(t->numChannels, silenceBlockFrames);

    auto legalName = juce::File::createLegalFileName(name);
    if (legalName.isEmpty())
        legalName = "Track";
    auto file = sessionFolder.getChildFile(legalName + ".wav");
    if (file.exists())
        file = sessionFolder.getNonexistentChildFile(legalName, ".wav", false);

    auto* fos = new juce::FileOutputStream(file);
    if (fos->failedToOpen())
    {
        delete fos;
    }
    else
    {
        juce::WavAudioFormat wavFormat;
        t->writer.reset(wavFormat.createWriterFor(fos, sampleRate, (unsigned int)t->numChannels, 16, {}, 0));
        if (t->writer == nullptr)
            delete fos;
    }

    // A track without a writer is still published so the audio thread stops
    // asking for it; the writer thread just discards its samples.
    tracks.push_back(std::move(t));
    return tracks.back().get();
}

void SessionRecorder::serviceTrackRequests()
{
    for (auto& r : requests)
    {
        if (r.state.load(std::memory_order_acquire) != 2)
            continue;

        bool alreadyExists = false;
        for (auto& slot : remoteTracks)
        {
            Track* existing = slot.load(std::memory_order_acquire);
            if (existing != nullptr && std::strncmp(existing->key, r.key, keyLength) == 0)
            {
                alreadyExists = true;
                break;
            }
        }

        if (!alreadyExists)
        {
            for (auto& slot : remoteTracks)
            {
                if (slot.load(std::memory_order_acquire) != nullptr)
                    continue;

                const juce::String userName = juce::String::fromUTF8(r.key);
                Track* t = createTrack("User_" + userName, r.numChannels);
                std::memcpy(t->key, r.key, keyLength);
                slot.store(t, std::memory_order_release);
                break;
            }
        }

        r.state.store(0, std::memory_order_release);
    }
}

void SessionRecorder::writerThreadFunc()
{
    try
    {
        // Create output subfolder with timestamp
        auto timestamp = juce::Time::getCurrentTime().formatted("%Y-%m-%d_%H-%M-%S");
        sessionFolder = outputFolder.getChildFile("NINJAMplus_" + timestamp);
        if (!sessionFolder.createDirectory())
        {
            initFailed = true;
            starting = false;
            return;
        }

        tracks.clear();

        Track* master = createTrack("Master", 2);
        if (master->writer == nullptr)
        {
            initFailed = true;
            for (auto& tc : tracks)
                cleanupTrack(*tc);
            tracks.clear();
            starting = false;
            return;
        }
        masterTrack.store(master, std::memory_order_release);

        if (pendingLocalStereoMix)
        {
            localMixTrack.store(createTrack("Local_Mix", 2), std::memory_order_release);
        }
        else
        {
            for (int i = 0; i < pendingNumLocalCh && i < maxLocalChannels; ++i)
                localTracks[(size_t)i].store(createTrack("Local_" + juce::String(i + 1), 1),
                                             std::memory_order_release);
        }

        // Initialization complete
        timelinePosition.store(0, std::memory_order_relaxed);
        starting = false;
        recording.store(true, std::memory_order_release);

        // --- Write loop ---
        while (!writerShouldExit.load(std::memory_order_relaxed))
        {
            serviceTrackRequests();

            bool anyData = false;
            // Index loop: serviceTrackRequests is the only thing that grows
            // `tracks`, and it runs on this thread.
            for (size_t i = 0; i < tracks.size(); ++i)
                anyData = writeTrackStep(*tracks[i]) || anyData;

            if (!anyData)
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }

        // Flush phase
        finishing = true;

        const int totalTracks = (int)tracks.size();
        int flushedTracks = 0;
        for (auto& t : tracks)
        {
            while (writeTrackStep(*t)) {}
            ++flushedTracks;
            flushProgress = (float)flushedTracks / (float)juce::jmax(1, totalTracks);
        }

        // Stop audio thread from accessing tracks
        recording.store(false, std::memory_order_release);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        clearTrackPointers();

        for (auto& t : tracks)
            cleanupTrack(*t);

        finishing = false;
    }
    catch (...)
    {
        recording.store(false, std::memory_order_release);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        clearTrackPointers();
        starting = false;
        finishing = false;
        initFailed = true;
        for (auto& t : tracks)
            cleanupTrack(*t);
    }
}

// Writes at most one chunk (silence or audio) for this track.
// Returns true if anything was consumed.
bool SessionRecorder::writeTrackStep(Track& track)
{
    const int nch = track.numChannels;

    if (track.silenceRemaining > 0)
    {
        const int frames = (int)juce::jmin<int64_t>(track.silenceRemaining, silenceBlockFrames);
        if (track.writer != nullptr)
        {
            track.writeBuffer.clear(0, frames);
            track.writer->writeFromAudioSampleBuffer(track.writeBuffer, 0, frames);
        }
        track.silenceRemaining -= frames;
        return true;
    }

    const int64_t rp = track.readCount.load(std::memory_order_relaxed);
    const int64_t wp = track.writeCount.load(std::memory_order_acquire);
    int64_t limit = wp;

    const int tail = track.markerTail.load(std::memory_order_relaxed);
    if (tail != track.markerHead.load(std::memory_order_acquire))
    {
        const auto& marker = track.markers[(size_t)tail];
        if (marker.atFrame <= rp)
        {
            track.silenceRemaining = marker.silenceFrames;
            track.markerTail.store((tail + 1) % maxGapMarkers, std::memory_order_release);
            return true;
        }
        limit = juce::jmin(limit, marker.atFrame);
    }

    const int toRead = (int)juce::jmin<int64_t>(dataBlockFrames, limit - rp);
    if (toRead <= 0)
        return false;

    if (track.writer != nullptr)
    {
        const int capacity = track.ringCapacity;
        for (int ch = 0; ch < nch; ++ch)
        {
            float* dest = track.writeBuffer.getWritePointer(ch);
            for (int i = 0; i < toRead; ++i)
            {
                const int frame = (int)((rp + i) % capacity);
                dest[i] = track.ringBuffer[(size_t)frame * (size_t)nch + (size_t)ch];
            }
        }
        track.writer->writeFromAudioSampleBuffer(track.writeBuffer, 0, toRead);
    }

    track.readCount.store(rp + toRead, std::memory_order_release);
    return true;
}

void SessionRecorder::advanceTimeline(int numSamples)
{
    if (!recording.load(std::memory_order_acquire) || numSamples <= 0)
        return;
    timelinePosition.store(timelinePosition.load(std::memory_order_relaxed) + numSamples,
                           std::memory_order_relaxed);
}

void SessionRecorder::pushSamples(Track& track, const float* interleaved, int numFrames)
{
    if (numFrames <= 0 || track.ringCapacity <= 1)
        return;

    // Fill anything this track missed since it last wrote (or since recording
    // started) with silence, so it stays aligned with the shared timeline.
    // Several writes within one block simply follow on from each other.
    const int64_t gap = timelinePosition.load(std::memory_order_relaxed) - track.timelineFrames;
    if (gap > 0)
    {
        const int head = track.markerHead.load(std::memory_order_relaxed);
        const int next = (head + 1) % maxGapMarkers;
        if (next != track.markerTail.load(std::memory_order_acquire))
        {
            auto& marker = track.markers[(size_t)head];
            marker.atFrame = track.writeCount.load(std::memory_order_relaxed);
            marker.silenceFrames = gap;
            track.markerHead.store(next, std::memory_order_release);
            track.timelineFrames += gap;
        }
        // If the marker queue is full the gap is retried on the next write.
    }

    const int nch = track.numChannels;
    const int capacity = track.ringCapacity;
    const int64_t wp = track.writeCount.load(std::memory_order_relaxed);
    const int64_t rp = track.readCount.load(std::memory_order_acquire);
    const int64_t freeFrames = capacity - 1 - (wp - rp);

    // On overflow drop this chunk; the next write sees the hole as a gap and
    // it ends up as silence instead of shifting the rest of the track.
    if (freeFrames < numFrames)
        return;

    for (int i = 0; i < numFrames; ++i)
    {
        const int frame = (int)((wp + i) % capacity);
        float* dest = track.ringBuffer.data() + (size_t)frame * (size_t)nch;
        const float* src = interleaved + (size_t)i * (size_t)nch;
        for (int ch = 0; ch < nch; ++ch)
            dest[ch] = src[ch];
    }

    track.writeCount.store(wp + numFrames, std::memory_order_release);
    track.timelineFrames += numFrames;
}

void SessionRecorder::pushStereo(Track& track, const float* left, const float* right, int numFrames)
{
    if (track.numChannels != 2)
        return;

    float inter[512];
    int processed = 0;
    while (processed < numFrames)
    {
        const int chunk = juce::jmin(256, numFrames - processed);
        for (int i = 0; i < chunk; ++i)
        {
            inter[i * 2] = left[processed + i];
            inter[i * 2 + 1] = right[processed + i];
        }
        pushSamples(track, inter, chunk);
        processed += chunk;
    }
}

void SessionRecorder::writeMasterBlock(const float* left, const float* right, int numSamples)
{
    if (!recording.load(std::memory_order_acquire))
        return;
    if (Track* t = masterTrack.load(std::memory_order_acquire))
        pushStereo(*t, left, right, numSamples);
}

void SessionRecorder::writeLocalChannel(int channel, const float* data, int numSamples)
{
    if (!recording.load(std::memory_order_acquire))
        return;
    if (channel < 0 || channel >= maxLocalChannels)
        return;
    Track* t = localTracks[(size_t)channel].load(std::memory_order_acquire);
    if (t == nullptr || t->numChannels != 1)
        return;
    pushSamples(*t, data, numSamples);
}

void SessionRecorder::writeLocalMix(const float* left, const float* right, int numSamples)
{
    if (!recording.load(std::memory_order_acquire))
        return;
    if (Track* t = localMixTrack.load(std::memory_order_acquire))
        pushStereo(*t, left, right, numSamples);
}

SessionRecorder::Track* SessionRecorder::findOrRequestRemoteTrack(const char* userName, int userIndex, int numChannels)
{
    char key[keyLength];
    copyKey(key, keyLength, userName, userIndex);

    for (auto& slot : remoteTracks)
    {
        Track* t = slot.load(std::memory_order_acquire);
        if (t != nullptr && std::strncmp(t->key, key, keyLength) == 0)
            return t;
    }

    // Not heard before: ask the writer thread to create a track. The first few
    // milliseconds are lost while the file opens; the silence padding keeps
    // the track aligned regardless.
    for (auto& r : requests)
    {
        if (r.state.load(std::memory_order_acquire) == 2
            && std::strncmp(r.key, key, keyLength) == 0)
            return nullptr; // already requested
    }

    for (auto& r : requests)
    {
        int expected = 0;
        if (r.state.compare_exchange_strong(expected, 1, std::memory_order_acq_rel))
        {
            std::memcpy(r.key, key, keyLength);
            r.numChannels = juce::jlimit(1, 16, numChannels);
            r.state.store(2, std::memory_order_release);
            break;
        }
    }
    return nullptr;
}

void SessionRecorder::writeRemoteUser(const char* userName, int userIndex,
                                      const float* left, const float* right, int numSamples)
{
    if (!recording.load(std::memory_order_acquire))
        return;
    if (Track* t = findOrRequestRemoteTrack(userName, userIndex, 2))
        pushStereo(*t, left, right, numSamples);
}

void SessionRecorder::writeRemoteUserInterleaved(const char* userName, int userIndex,
                                                 const float* interleaved,
                                                 int numChannels, int numFrames)
{
    if (!recording.load(std::memory_order_acquire))
        return;

    if (numChannels <= 2)
    {
        Track* t = findOrRequestRemoteTrack(userName, userIndex, 2);
        if (t == nullptr)
            return;

        if (t->numChannels == 2 && numChannels == 2)
        {
            pushSamples(*t, interleaved, numFrames);
            return;
        }
        if (t->numChannels == 2 && numChannels == 1)
        {
            pushStereo(*t, interleaved, interleaved, numFrames);
            return;
        }
    }

    writeRemoteUserMultichannel(userName, userIndex, interleaved, numChannels, numFrames);
}

void SessionRecorder::writeRemoteUserMultichannel(const char* userName, int userIndex,
                                                  const float* interleaved,
                                                  int numChannels, int numFrames)
{
    if (!recording.load(std::memory_order_acquire) || numChannels <= 0)
        return;
    Track* t = findOrRequestRemoteTrack(userName, userIndex, numChannels);
    if (t == nullptr)
        return;

    if (t->numChannels == numChannels)
    {
        pushSamples(*t, interleaved, numFrames);
        return;
    }

    if (t->numChannels == 2 && numChannels == 1)
    {
        pushStereo(*t, interleaved, interleaved, numFrames);
        return;
    }

    // Channel count changed since the track was created: fit to the track.
    const int outCh = t->numChannels;
    float inter[512];
    int processed = 0;
    while (processed < numFrames)
    {
        const int chunk = juce::jmin(512 / outCh, numFrames - processed);
        for (int i = 0; i < chunk; ++i)
            for (int ch = 0; ch < outCh; ++ch)
                inter[i * outCh + ch] = ch < numChannels
                    ? interleaved[(size_t)(processed + i) * (size_t)numChannels + (size_t)ch]
                    : 0.0f;
        pushSamples(*t, inter, chunk);
        processed += chunk;
    }
}

bool SessionRecorder::stopRecording()
{
    if (!recording.load(std::memory_order_acquire) && !starting.load(std::memory_order_acquire))
        return false;

    writerShouldExit = true;
    if (writerThread.joinable())
        writerThread.join();

    return true;
}

void SessionRecorder::cleanupTrack(Track& track)
{
    // The writer owns its FileOutputStream; resetting it finalises the WAV header.
    track.writer.reset();
}

float SessionRecorder::getFlushProgress() const
{
    return flushProgress.load(std::memory_order_relaxed);
}

juce::String SessionRecorder::getStatusMessage() const
{
    if (initFailed.load(std::memory_order_acquire))
        return "Recording failed!";
    if (starting.load(std::memory_order_acquire))
        return "Starting recording...";
    if (recording.load(std::memory_order_acquire) && !finishing.load(std::memory_order_relaxed))
        return "Recording to " + outputFolder.getFileName();
    if (finishing.load(std::memory_order_relaxed))
        return "Finishing... " + juce::String(juce::roundToInt(flushProgress.load() * 100.0f)) + "%";
    return {};
}
