#include "Vst3PluginRack.h"

struct Vst3PluginRack::HostedPlugin
{
    juce::PluginDescription description;
    std::unique_ptr<juce::AudioPluginInstance> instance;
    juce::AudioBuffer<float> processBuffer;
    juce::AudioBuffer<float> outputDelayBuffer;
    juce::MidiBuffer midiBuffer;
    int outputDelaySamples = 0;
    int currentOutputDelay = 0;
    int outputDelayWritePosition = 0;
};

class Vst3PluginRack::ScanJob final : public juce::ThreadPoolJob
{
public:
    ScanJob(Vst3PluginRack& rackIn, juce::File folderIn)
        : juce::ThreadPoolJob("NINJAM VST3 scan"), rack(rackIn), folder(std::move(folderIn))
    {
    }

    JobStatus runJob() override
    {
        rack.scanFolder(folder);
        juce::WeakReference<Vst3PluginRack> safeRack(&rack);
        juce::MessageManager::callAsync([safeRack]
        {
            if (auto* owner = safeRack.get())
                owner->scanning.store(false, std::memory_order_release);
        });
        return jobHasFinished;
    }

private:
    Vst3PluginRack& rack;
    juce::File folder;
};

Vst3PluginRack::Vst3PluginRack()
{
#if JUCE_PLUGINHOST_VST3
    formatManager.addFormat(std::make_unique<juce::VST3PluginFormat>());
    available = true;
#endif
    deadMansPedalFile = juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory)
                            .getChildFile("NINJAMplus")
                            .getChildFile("vst3-scan-blacklist.txt");
    deadMansPedalFile.getParentDirectory().createDirectory();
    outputBuffer.setSize(2, 8192, false, true, true);
    dryCompensationBuffer.setSize(2, maxCompensationSamples + 1, false, true, true);
    instrumentMixBuffer.setSize(2, 8192, false, true, true);
    outputBuffer.clear();
    dryCompensationBuffer.clear();
    instrumentMixBuffer.clear();
}

Vst3PluginRack::~Vst3PluginRack()
{
    masterReference.clear();
    backgroundJobs.removeAllJobs(true, 30000);
    stateCaptureInProgress.store(true, std::memory_order_release);
    for (auto& slot : activeSlots)
        slot.store(nullptr, std::memory_order_release);
    while (audioReaders.load(std::memory_order_acquire) != 0)
        juce::Thread::sleep(1);
    for (auto& slot : slots)
        if (slot != nullptr && slot->instance != nullptr)
            slot->instance->releaseResources();
    for (auto& slot : retiredSlots)
        if (slot != nullptr && slot->instance != nullptr)
            slot->instance->releaseResources();
}

bool Vst3PluginRack::isAvailable() const
{
    return available;
}

bool Vst3PluginRack::isScanning() const
{
    return scanning.load(std::memory_order_acquire);
}

Vst3PluginRack::ScanStatus Vst3PluginRack::getScanStatus() const
{
    const juce::ScopedLock lock(scanStatusLock);
    return scanStatus;
}

void Vst3PluginRack::setScanStatus(const ScanStatus& status)
{
    const juce::ScopedLock lock(scanStatusLock);
    scanStatus = status;
}

juce::StringArray Vst3PluginRack::getSearchPaths() const
{
    const juce::ScopedLock lock(searchPathsLock);
    return searchPaths;
}

void Vst3PluginRack::setSearchPaths(const juce::StringArray& paths)
{
    juce::StringArray normalisedPaths;
    for (auto path : paths)
    {
        path = path.trim();
        if (path.isEmpty())
            continue;
        const juce::File directory(path);
        const auto fullPath = directory.getFullPathName();
        if (!normalisedPaths.contains(fullPath, true))
            normalisedPaths.add(fullPath);
    }
    const juce::ScopedLock lock(searchPathsLock);
    searchPaths = std::move(normalisedPaths);
}

juce::AudioPluginFormat* Vst3PluginRack::getVst3Format() const
{
    for (auto* format : formatManager.getFormats())
        if (format != nullptr && format->getName().equalsIgnoreCase("VST3"))
            return format;
    return nullptr;
}

void Vst3PluginRack::scan(const juce::File& folder)
{
    if (!available || scanning.exchange(true, std::memory_order_acq_rel))
        return;

    ScanStatus status;
    status.pluginName = "Searching for VST3 bundles...";
    status.folder = folder.isDirectory()
        ? folder.getFullPathName()
        : "Default VST3 locations and configured search folders";
    setScanStatus(status);
    backgroundJobs.addJob(new ScanJob(*this, folder), true);
}

void Vst3PluginRack::scanFolder(const juce::File& folder)
{
    auto* format = getVst3Format();
    if (format == nullptr)
    {
        ScanStatus status;
        status.pluginName = "VST3 format unavailable";
        status.complete = true;
        status.total = 0;
        status.remaining = 0;
        setScanStatus(status);
        return;
    }

    juce::FileSearchPath paths = format->getDefaultLocationsToSearch();
    for (const auto& searchPath : getSearchPaths())
        paths.add(searchPath);
    if (folder.isDirectory())
        paths.add(folder.getFullPathName());

    const auto files = format->searchPathsForPlugins(paths, true, false);
    juce::KnownPluginList scannedPlugins;
    int scanned = 0;
    bool cancelled = false;
    for (int index = 0; index < files.size(); ++index)
    {
        if (juce::Thread::getCurrentThread()->threadShouldExit())
        {
            cancelled = true;
            break;
        }

        const auto& file = files[index];
        ScanStatus status;
        status.pluginName = format->getNameOfPluginFromIdentifier(file);
        if (status.pluginName.isEmpty())
            status.pluginName = juce::File(file).getFileName();
        status.folder = juce::File(file).getParentDirectory().getFullPathName();
        status.scanned = scanned;
        status.total = files.size();
        status.remaining = files.size() - scanned;
        status.progress = files.isEmpty() ? 1.0 : (double)scanned / (double)files.size();
        setScanStatus(status);

        juce::OwnedArray<juce::PluginDescription> found;
        scannedPlugins.scanAndAddFile(file, true, found, *format);
        ++scanned;
    }

    const juce::ScopedLock lock(pluginListLock);
    for (const auto& description : scannedPlugins.getTypes())
        knownPlugins.addType(description);

    auto status = getScanStatus();
    status.scanned = scanned;
    status.total = files.size();
    status.remaining = files.size() - scanned;
    status.progress = files.isEmpty() ? 1.0 : (double)scanned / (double)files.size();
    status.complete = !cancelled && scanned == files.size();
    if (files.isEmpty())
    {
        status.pluginName = "No VST3 bundles found";
        status.folder.clear();
    }
    setScanStatus(status);
}

juce::Array<juce::PluginDescription> Vst3PluginRack::getPluginDescriptions() const
{
    auto* format = getVst3Format();
    if (format == nullptr)
        return {};
    const juce::ScopedLock lock(pluginListLock);
    return knownPlugins.getTypesForFormat(*format);
}

juce::String Vst3PluginRack::getSlotName(int slot) const
{
    if (slot < 0 || slot >= numSlots)
        return {};
    if (auto* plugin = activeSlots[(size_t)slot].load(std::memory_order_acquire))
        return plugin->description.name;
    return {};
}

bool Vst3PluginRack::isSlotLoading(int slot) const
{
    return slot >= 0 && slot < numSlots && loading[(size_t)slot].load(std::memory_order_acquire);
}

juce::String Vst3PluginRack::getSlotError(int slot) const
{
    if (slot < 0 || slot >= numSlots)
        return {};
    const juce::ScopedLock lock(slotStateLock);
    return slotErrors[(size_t)slot];
}

juce::AudioProcessor* Vst3PluginRack::getPluginForEditor(int slot) const
{
    if (slot < 0 || slot >= numSlots)
        return nullptr;
    auto* hosted = activeSlots[(size_t)slot].load(std::memory_order_acquire);
    return hosted != nullptr ? hosted->instance.get() : nullptr;
}

int Vst3PluginRack::getLatencySamples() const
{
    return reportedLatencySamples.load(std::memory_order_acquire);
}

void Vst3PluginRack::updateReportedLatency()
{
    int maximumInstrumentLatency = 0;
    int effectLatency = 0;
    for (auto& slot : activeSlots)
    {
        auto* hosted = slot.load(std::memory_order_acquire);
        if (hosted == nullptr || hosted->instance == nullptr)
            continue;
        const int latency = juce::jlimit(0, maxCompensationSamples, hosted->instance->getLatencySamples());
        if (hosted->description.isInstrument)
            maximumInstrumentLatency = juce::jmax(maximumInstrumentLatency, latency);
        else
            effectLatency = juce::jmin(maxCompensationSamples, effectLatency + latency);
    }
    reportedLatencySamples.store(juce::jmin(maxCompensationSamples, maximumInstrumentLatency + effectLatency),
                                 std::memory_order_release);
}

void Vst3PluginRack::load(int slot, const juce::PluginDescription& description, const juce::String& state)
{
    if (!available || slot < 0 || slot >= numSlots)
        return;

    const auto requestSerial = loadSerials[(size_t)slot].fetch_add(1, std::memory_order_acq_rel) + 1;
    loading[(size_t)slot].store(true, std::memory_order_release);
    setSlotError(slot, {});
    const auto weakThis = juce::WeakReference<Vst3PluginRack>(this);
    backgroundJobs.addJob([weakThis, slot, requestSerial, description, state]() mutable
    {
        if (auto* owner = weakThis.get())
        {
            juce::String error;
            const double initialSampleRate = owner->sampleRate.load(std::memory_order_acquire);
            const int initialBlockSize = owner->maximumBlockSize.load(std::memory_order_acquire);
            auto instance = owner->formatManager.createPluginInstance(description,
                                                                       initialSampleRate > 1.0 ? initialSampleRate : 44100.0,
                                                                       juce::jmax(1, initialBlockSize > 0 ? initialBlockSize : 512),
                                                                       error);
            auto instanceHolder = std::make_shared<std::unique_ptr<juce::AudioPluginInstance>>(std::move(instance));
            juce::MessageManager::callAsync([weakThis, slot, requestSerial, description, state, instanceHolder, error]() mutable
            {
                if (auto* safeOwner = weakThis.get())
                    safeOwner->finishLoad(slot, requestSerial, std::move(*instanceHolder), description, state, error);
            });
        }
    });
}

void Vst3PluginRack::finishLoad(int slot, juce::uint64 requestSerial,
                                std::unique_ptr<juce::AudioPluginInstance> instance,
                                const juce::PluginDescription& description, const juce::String& state,
                                const juce::String& error)
{
    if (slot < 0 || slot >= numSlots
        || loadSerials[(size_t)slot].load(std::memory_order_acquire) != requestSerial)
        return;

    if (instance == nullptr)
    {
        setSlotError(slot, error.isNotEmpty() ? error : "The VST3 could not be loaded.");
        loading[(size_t)slot].store(false, std::memory_order_release);
        return;
    }

    if (state.isNotEmpty())
    {
        juce::MemoryBlock pluginState;
        if (pluginState.fromBase64Encoding(state))
            instance->setStateInformation(pluginState.getData(), (int)pluginState.getSize());
    }

    const int channelCount = juce::jmax(1, instance->getTotalNumInputChannels(), instance->getTotalNumOutputChannels());
    auto hosted = std::make_unique<HostedPlugin>();
    hosted->description = description;
    hosted->instance = std::move(instance);
    hosted->processBuffer.setSize(channelCount,
                                  juce::jmax(8192, maximumBlockSize.load(std::memory_order_acquire)),
                                  false, true, true);
    hosted->outputDelayBuffer.setSize(2, maxCompensationSamples + 1, false, true, true);
    hosted->midiBuffer.ensureSize(65536);
    const double currentSampleRate = sampleRate.load(std::memory_order_acquire);
    const int currentMaximumBlockSize = maximumBlockSize.load(std::memory_order_acquire);
    if (currentSampleRate > 1.0)
        hosted->instance->prepareToPlay(currentSampleRate, juce::jmax(1, currentMaximumBlockSize));

    const juce::ScopedLock lock(slotStateLock);
    auto& currentSlot = slots[(size_t)slot];
    if (currentSlot != nullptr)
        retiredSlots.push_back(std::move(currentSlot));
    currentSlot = std::move(hosted);
    activeSlots[(size_t)slot].store(currentSlot.get(), std::memory_order_release);
    slotErrors[(size_t)slot].clear();
    loading[(size_t)slot].store(false, std::memory_order_release);
    updateReportedLatency();
}

void Vst3PluginRack::unload(int slot)
{
    if (slot < 0 || slot >= numSlots)
        return;

    loadSerials[(size_t)slot].fetch_add(1, std::memory_order_acq_rel);
    loading[(size_t)slot].store(false, std::memory_order_release);
    activeSlots[(size_t)slot].store(nullptr, std::memory_order_release);
    const juce::ScopedLock lock(slotStateLock);
    if (slots[(size_t)slot] != nullptr)
        retiredSlots.push_back(std::move(slots[(size_t)slot]));
    slotErrors[(size_t)slot].clear();
    updateReportedLatency();
}

void Vst3PluginRack::prepare(double newSampleRate, int samplesPerBlock)
{
    sampleRate.store(newSampleRate, std::memory_order_release);
    maximumBlockSize.store(juce::jmax(1, samplesPerBlock), std::memory_order_release);
    const int blockSize = maximumBlockSize.load(std::memory_order_acquire);
    if (outputBuffer.getNumSamples() < juce::jmax(8192, blockSize))
    {
        outputBuffer.setSize(2, juce::jmax(8192, blockSize), false, true, true);
        instrumentMixBuffer.setSize(2, juce::jmax(8192, blockSize), false, true, true);
    }
    dryCompensationBuffer.clear();
    dryCompensationWritePosition = 0;

    const juce::ScopedLock lock(slotStateLock);
    auto prepareHosted = [this, blockSize](std::unique_ptr<HostedPlugin>& hosted)
    {
        if (hosted == nullptr || hosted->instance == nullptr)
            return;
        hosted->instance->releaseResources();
        hosted->processBuffer.setSize(hosted->processBuffer.getNumChannels(),
                                      juce::jmax(8192, blockSize), false, true, true);
        hosted->outputDelayBuffer.clear();
        hosted->outputDelayWritePosition = 0;
        hosted->instance->prepareToPlay(sampleRate.load(std::memory_order_acquire), blockSize);
    };
    for (auto& slot : slots)
        prepareHosted(slot);
}

void Vst3PluginRack::release()
{
    const juce::ScopedLock lock(slotStateLock);
    for (auto& slot : slots)
        if (slot != nullptr && slot->instance != nullptr)
            slot->instance->releaseResources();
}

bool Vst3PluginRack::process(float* monoSamples, int numSamples, const juce::MidiBuffer& midiMessages,
                             const float* stereoLeft, const float* stereoRight, float stereoGain)
{
    if (!available || numSamples <= 0 || numSamples > outputBuffer.getNumSamples())
        return false;

    audioReaders.fetch_add(1, std::memory_order_acq_rel);
    struct ReaderGuard
    {
        std::atomic<int>& readers;
        ~ReaderGuard() { readers.fetch_sub(1, std::memory_order_release); }
    } readerGuard { audioReaders };

    if (stateCaptureInProgress.load(std::memory_order_acquire))
        return false;

    std::array<HostedPlugin*, numSlots> hostedPlugins {};
    int maximumInstrumentLatency = 0;
    int effectLatency = 0;
    bool anyPlugin = false;
    for (int slot = 0; slot < numSlots; ++slot)
    {
        hostedPlugins[(size_t)slot] = activeSlots[(size_t)slot].load(std::memory_order_acquire);
        auto* hosted = hostedPlugins[(size_t)slot];
        if (hosted == nullptr || hosted->instance == nullptr)
            continue;
        anyPlugin = true;
        const int latency = juce::jlimit(0, maxCompensationSamples, hosted->instance->getLatencySamples());
        if (hosted->description.isInstrument)
            maximumInstrumentLatency = juce::jmax(maximumInstrumentLatency, latency);
        else
            effectLatency = juce::jmin(maxCompensationSamples, effectLatency + latency);
    }
    reportedLatencySamples.store(juce::jmin(maxCompensationSamples, maximumInstrumentLatency + effectLatency),
                                 std::memory_order_release);

    if (!anyPlugin)
    {
        if (dryCompensationDelay != 0)
        {
            dryCompensationBuffer.clear();
            dryCompensationWritePosition = 0;
            dryCompensationDelay = 0;
        }
        return false;
    }

    if (dryCompensationDelay != maximumInstrumentLatency)
    {
        dryCompensationBuffer.clear();
        dryCompensationWritePosition = 0;
        dryCompensationDelay = maximumInstrumentLatency;
    }

    const int delayBufferSize = dryCompensationBuffer.getNumSamples();
    for (int sample = 0; sample < numSamples; ++sample)
    {
        const float monoInput = monoSamples[sample];
        const float stereoDifference = stereoLeft != nullptr && stereoRight != nullptr
            ? 0.5f * (stereoLeft[sample] - stereoRight[sample]) * stereoGain
            : 0.0f;
        for (int channel = 0; channel < 2; ++channel)
        {
            const float input = monoInput + (channel == 0 ? stereoDifference : -stereoDifference);
            if (dryCompensationDelay == 0)
                outputBuffer.setSample(channel, sample, input);
            else
            {
                float* delayData = dryCompensationBuffer.getWritePointer(channel);
                int readPosition = dryCompensationWritePosition - dryCompensationDelay;
                if (readPosition < 0)
                    readPosition += delayBufferSize;
                delayData[dryCompensationWritePosition] = input;
                outputBuffer.setSample(channel, sample, delayData[readPosition]);
            }
        }
        if (++dryCompensationWritePosition >= delayBufferSize)
            dryCompensationWritePosition = 0;
    }

    instrumentMixBuffer.clear(0, 0, numSamples);
    instrumentMixBuffer.clear(1, 0, numSamples);
    for (auto* hosted : hostedPlugins)
    {
        if (hosted == nullptr || hosted->instance == nullptr || !hosted->description.isInstrument)
            continue;

        auto& plugin = *hosted->instance;
        auto& pluginBuffer = hosted->processBuffer;
        if (numSamples > pluginBuffer.getNumSamples())
            continue;
        pluginBuffer.clear(0, 0, numSamples);
        hosted->midiBuffer.clear();
        hosted->midiBuffer.addEvents(midiMessages, 0, numSamples, 0);
        plugin.processBlock(pluginBuffer, hosted->midiBuffer);

        hosted->outputDelaySamples = juce::jlimit(0, maxCompensationSamples,
                                                   maximumInstrumentLatency - juce::jlimit(0, maxCompensationSamples,
                                                                                         plugin.getLatencySamples()));
        if (hosted->currentOutputDelay != hosted->outputDelaySamples)
        {
            hosted->outputDelayBuffer.clear();
            hosted->outputDelayWritePosition = 0;
            hosted->currentOutputDelay = hosted->outputDelaySamples;
        }
        const int numOutputs = plugin.getTotalNumOutputChannels();
        if (numOutputs <= 0)
            continue;
        const int outputDelayBufferSize = hosted->outputDelayBuffer.getNumSamples();
        for (int sample = 0; sample < numSamples; ++sample)
        {
            for (int channel = 0; channel < 2; ++channel)
            {
                const int outputChannel = juce::jmin(channel, numOutputs - 1);
                const float output = outputChannel < pluginBuffer.getNumChannels()
                    ? pluginBuffer.getSample(outputChannel, sample) : 0.0f;
                if (hosted->currentOutputDelay == 0)
                    instrumentMixBuffer.addSample(channel, sample, output * stereoGain);
                else
                {
                    float* delayData = hosted->outputDelayBuffer.getWritePointer(channel);
                    int readPosition = hosted->outputDelayWritePosition - hosted->currentOutputDelay;
                    if (readPosition < 0)
                        readPosition += outputDelayBufferSize;
                    delayData[hosted->outputDelayWritePosition] = output;
                    instrumentMixBuffer.addSample(channel, sample, delayData[readPosition] * stereoGain);
                }
            }
            if (++hosted->outputDelayWritePosition >= outputDelayBufferSize)
                hosted->outputDelayWritePosition = 0;
        }
    }

    outputBuffer.addFrom(0, 0, instrumentMixBuffer, 0, 0, numSamples);
    outputBuffer.addFrom(1, 0, instrumentMixBuffer, 1, 0, numSamples);

    for (auto* hosted : hostedPlugins)
    {
        if (hosted == nullptr || hosted->instance == nullptr || hosted->description.isInstrument)
            continue;

        auto& plugin = *hosted->instance;
        auto& pluginBuffer = hosted->processBuffer;
        if (numSamples > pluginBuffer.getNumSamples())
            continue;
        const int numInputs = plugin.getTotalNumInputChannels();
        const int numOutputs = plugin.getTotalNumOutputChannels();
        pluginBuffer.clear(0, 0, numSamples);
        for (int channel = 0; channel < juce::jmin(numInputs, pluginBuffer.getNumChannels()); ++channel)
        {
            if (channel < 2)
                pluginBuffer.copyFrom(channel, 0, outputBuffer, channel, 0, numSamples);
        }
        hosted->midiBuffer.clear();
        plugin.processBlock(pluginBuffer, hosted->midiBuffer);
        if (numOutputs <= 0)
            continue;

        outputBuffer.clear(0, 0, numSamples);
        outputBuffer.clear(1, 0, numSamples);
        for (int channel = 0; channel < 2; ++channel)
        {
            const int outputChannel = juce::jmin(channel, numOutputs - 1);
            if (outputChannel < pluginBuffer.getNumChannels())
                outputBuffer.copyFrom(channel, 0, pluginBuffer, outputChannel, 0, numSamples);
        }
    }

    const float* left = outputBuffer.getReadPointer(0);
    const float* right = outputBuffer.getReadPointer(1);
    for (int sample = 0; sample < numSamples; ++sample)
        monoSamples[sample] = 0.5f * (left[sample] + right[sample]);
    return true;
}

void Vst3PluginRack::writeState(juce::ValueTree& state)
{
    stateCaptureInProgress.store(true, std::memory_order_release);
    while (audioReaders.load(std::memory_order_acquire) != 0)
        juce::Thread::sleep(1);

    {
        const juce::ScopedLock lock(slotStateLock);
        for (int slot = 0; slot < numSlots; ++slot)
        {
            const auto& hosted = slots[(size_t)slot];
            if (hosted == nullptr || hosted->instance == nullptr)
                continue;
            if (auto xml = hosted->description.createXml())
                state.setProperty("vst3Slot" + juce::String(slot), xml->toString(), nullptr);
            juce::MemoryBlock pluginState;
            hosted->instance->getStateInformation(pluginState);
            state.setProperty("vst3SlotState" + juce::String(slot), pluginState.toBase64Encoding(), nullptr);
        }
    }

    stateCaptureInProgress.store(false, std::memory_order_release);
}

void Vst3PluginRack::restoreState(const juce::ValueTree& state)
{
    for (int slot = 0; slot < numSlots; ++slot)
    {
        const auto xmlText = state.getProperty("vst3Slot" + juce::String(slot)).toString();
        if (xmlText.isEmpty())
        {
            unload(slot);
            continue;
        }

        auto xml = juce::XmlDocument::parse(xmlText);
        juce::PluginDescription description;
        if (xml == nullptr || !description.loadFromXml(*xml))
            continue;
        load(slot, description, state.getProperty("vst3SlotState" + juce::String(slot)).toString());
    }
}

void Vst3PluginRack::collectRetired()
{
    if (audioReaders.load(std::memory_order_acquire) != 0)
        return;
    const juce::ScopedLock lock(slotStateLock);
    if (audioReaders.load(std::memory_order_acquire) != 0)
        return;
    for (auto it = retiredSlots.begin(); it != retiredSlots.end();)
    {
        if (*it == nullptr || (*it)->instance == nullptr || (*it)->instance->getActiveEditor() == nullptr)
        {
            if (*it != nullptr && (*it)->instance != nullptr)
                (*it)->instance->releaseResources();
            it = retiredSlots.erase(it);
        }
        else
        {
            ++it;
        }
    }
}

void Vst3PluginRack::setSlotError(int slot, const juce::String& error)
{
    const juce::ScopedLock lock(slotStateLock);
    slotErrors[(size_t)slot] = error;
}
