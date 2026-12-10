#pragma once

#include <JuceHeader.h>
#include <array>
#include <memory>
#include <vector>

class Vst3PluginRack final : private juce::ChangeBroadcaster
{
public:
    static constexpr int numSlots = 4;

    struct ScanStatus
    {
        juce::String pluginName;
        juce::String folder;
        int scanned = 0;
        int total = -1;
        int remaining = -1;
        double progress = 0.0;
        bool complete = false;
    };

    Vst3PluginRack();
    ~Vst3PluginRack();

    bool isAvailable() const;
    bool isScanning() const;
    ScanStatus getScanStatus() const;
    juce::StringArray getSearchPaths() const;
    void setSearchPaths(const juce::StringArray& paths);
    void scan(const juce::File& folder = {});
    juce::Array<juce::PluginDescription> getPluginDescriptions() const;
    juce::String getSlotName(int slot) const;
    bool isSlotLoading(int slot) const;
    juce::String getSlotError(int slot) const;
    juce::AudioProcessor* getPluginForEditor(int slot) const;
    int getLatencySamples() const;
    void load(int slot, const juce::PluginDescription& description, const juce::String& state = {});
    void unload(int slot);
    void prepare(double sampleRate, int samplesPerBlock);
    void release();
    bool process(float* monoSamples, int numSamples, const juce::MidiBuffer& midiMessages,
                 const float* stereoLeft = nullptr, const float* stereoRight = nullptr,
                 float stereoGain = 1.0f);
    const juce::AudioBuffer<float>& getOutputBuffer() const { return outputBuffer; }
    void writeState(juce::ValueTree& state);
    void restoreState(const juce::ValueTree& state);
    void collectRetired();

private:
    struct HostedPlugin;
    class ScanJob;

    juce::AudioPluginFormatManager formatManager;
    juce::KnownPluginList knownPlugins;
    juce::CriticalSection pluginListLock;
    juce::StringArray searchPaths;
    juce::CriticalSection searchPathsLock;
    juce::ThreadPool backgroundJobs { 1 };
    std::array<std::unique_ptr<HostedPlugin>, numSlots> slots;
    std::vector<std::unique_ptr<HostedPlugin>> retiredSlots;
    std::array<std::atomic<HostedPlugin*>, numSlots> activeSlots {};
    std::array<std::atomic<bool>, numSlots> loading {};
    std::array<std::atomic<juce::uint64>, numSlots> loadSerials {};
    std::array<juce::String, numSlots> slotErrors;
    juce::CriticalSection slotStateLock;
    static constexpr int maxCompensationSamples = 131072;
    juce::AudioBuffer<float> outputBuffer;
    juce::AudioBuffer<float> dryCompensationBuffer;
    juce::AudioBuffer<float> instrumentMixBuffer;
    int dryCompensationDelay = 0;
    int dryCompensationWritePosition = 0;
    std::atomic<int> reportedLatencySamples { 0 };
    std::atomic<int> audioReaders { 0 };
    std::atomic<bool> stateCaptureInProgress { false };
    std::atomic<bool> scanning { false };
    ScanStatus scanStatus;
    mutable juce::CriticalSection scanStatusLock;
    std::atomic<double> sampleRate { 0.0 };
    std::atomic<int> maximumBlockSize { 0 };
    juce::File deadMansPedalFile;
    bool available = false;

    juce::AudioPluginFormat* getVst3Format() const;
    void scanFolder(const juce::File& folder);
    void finishLoad(int slot, juce::uint64 requestSerial, std::unique_ptr<juce::AudioPluginInstance> instance,
                    const juce::PluginDescription& description, const juce::String& state,
                    const juce::String& error);
    void updateReportedLatency();
    void setScanStatus(const ScanStatus& status);
    void setSlotError(int slot, const juce::String& error);
    JUCE_DECLARE_WEAK_REFERENCEABLE(Vst3PluginRack)
};
