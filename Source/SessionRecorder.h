#pragma once

#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_audio_formats/juce_audio_formats.h>
#include <array>
#include <atomic>
#include <cstdint>
#include <vector>
#include <thread>

// SessionRecorder captures all audio tracks during a NINJAM session and
// writes them as separate WAV files in a subfolder. Each track (master mix,
// local channels, remote users) gets its own .wav file.
//
// All files share one timeline that starts when recording starts and advances
// once per audio block (advanceTimeline). Remote user tracks are created the
// first time a user is heard, so people who join mid-recording get a file too.
// Anything a track missed (time before the user joined, intervals they didn't
// send, dropouts) is written as silence, so every file lines up with Master
// sample-for-sample and can be dropped straight into a DAW.
//
// Audio is captured on the real-time audio thread and buffered in lock-free
// ring buffers. A background writer thread drains them, writes the silence
// padding, and creates late tracks' WAV files.
class SessionRecorder
{
public:
    static constexpr int maxRemoteTracks = 64;
    static constexpr int maxLocalChannels = 8;

    SessionRecorder();
    ~SessionRecorder();

    // Starts recording. Heavy work (folder/file creation) is done on a
    // background thread. Remote user tracks are created on demand.
    bool startRecording(const juce::File& outputFolder,
                        double sampleRate,
                        int numLocalCh,
                        bool localAsStereoMix);

    // Stops recording and finalises all WAV files. Returns true on success.
    bool stopRecording();

    bool isRecording() const { return recording.load(std::memory_order_acquire); }
    bool isStarting() const { return starting.load(std::memory_order_acquire); }
    bool isFinishing() const { return finishing.load(std::memory_order_relaxed); }
    float getFlushProgress() const;

    // --- Audio-thread methods (non-blocking, drop on overflow) ---
    // Writes made during a block are placed at the block's start on the timeline;
    // call advanceTimeline once at the end of every block while recording.
    void advanceTimeline(int numSamples);
    void writeMasterBlock(const float* left, const float* right, int numSamples);
    void writeLocalChannel(int channel, const float* data, int numSamples);
    // Stereo mixdown of all local channels (used instead of per-channel
    // tracks when the recording was started with localAsStereoMix).
    void writeLocalMix(const float* left, const float* right, int numSamples);
    void writeRemoteUser(const char* userName, int userIndex,
                         const float* left, const float* right, int numSamples);
    void writeRemoteUserInterleaved(const char* userName, int userIndex,
                                    const float* interleaved, int numChannels, int numFrames);
    void writeRemoteUserMultichannel(const char* userName, int userIndex,
                                     const float* interleaved, int numChannels, int numFrames);

    juce::File getOutputFile() const { return outputFolder; }
    juce::String getStatusMessage() const;

private:
    static constexpr int keyLength = 96;
    static constexpr int maxGapMarkers = 64;

    struct GapMarker
    {
        int64_t atFrame = 0;        // absolute ring frame the silence goes before
        int64_t silenceFrames = 0;
    };

    struct Track
    {
        int numChannels = 0;
        juce::String name;
        char key[keyLength] = {};

        // Lock-free SPSC ring buffer (interleaved float samples), absolute counters
        std::vector<float> ringBuffer;
        int ringCapacity = 0;
        std::atomic<int64_t> writeCount { 0 };
        std::atomic<int64_t> readCount { 0 };

        // SPSC queue of silence to insert (audio thread -> writer thread)
        std::array<GapMarker, maxGapMarkers> markers {};
        std::atomic<int> markerHead { 0 };
        std::atomic<int> markerTail { 0 };

        // Audio thread only: how far along the shared timeline this track is
        int64_t timelineFrames = 0;

        // Writer thread only
        int64_t silenceRemaining = 0;
        std::unique_ptr<juce::AudioFormatWriter> writer;
        juce::AudioBuffer<float> writeBuffer;
    };

    struct TrackRequest
    {
        std::atomic<int> state { 0 }; // 0 free, 1 being filled, 2 ready for writer
        char key[keyLength] = {};
        int numChannels = 2;
    };

    // Owned by the writer thread (and the caller of start/stop while idle).
    std::vector<std::unique_ptr<Track>> tracks;

    // What the audio thread looks tracks up through.
    std::atomic<Track*> masterTrack { nullptr };
    std::atomic<Track*> localMixTrack { nullptr };
    std::array<std::atomic<Track*>, maxLocalChannels> localTracks {};
    std::array<std::atomic<Track*>, maxRemoteTracks> remoteTracks {};
    std::array<TrackRequest, maxRemoteTracks> requests;

    std::atomic<int64_t> timelinePosition { 0 };

    std::atomic<bool> recording { false };
    std::atomic<bool> starting { false };
    std::atomic<bool> initFailed { false };
    std::atomic<bool> finishing { false };
    std::atomic<float> flushProgress { 0.0f };
    juce::File outputFolder;
    juce::File sessionFolder;
    double sampleRate = 48000.0;

    int pendingNumLocalCh = 0;
    bool pendingLocalStereoMix = false;

    std::thread writerThread;
    std::atomic<bool> writerShouldExit { false };

    // Writer thread
    Track* createTrack(const juce::String& name, int numChannels);
    void serviceTrackRequests();
    bool writeTrackStep(Track& track);
    void clearTrackPointers();

    // Audio thread
    Track* findOrRequestRemoteTrack(const char* userName, int userIndex, int numChannels);
    void pushSamples(Track& track, const float* interleaved, int numFrames);
    void pushStereo(Track& track, const float* left, const float* right, int numFrames);

    void writerThreadFunc();
    void cleanupTrack(Track& track);

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(SessionRecorder)
};
