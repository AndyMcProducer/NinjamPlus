#pragma once

// Test-build-only timing log for processBlock (CMake: -DNINJAMPLUS_AUDIO_DIAGNOSTICS=ON).
//
// The audio thread only takes timestamps and pushes one fixed-size record per
// block into a preallocated lock-free queue. A low-priority thread does all the
// formatting and file writing. Nothing personal is logged: remote users appear
// only as slot numbers, and no server, device or project names are written.

#ifndef NINJAMPLUS_AUDIO_DIAGNOSTICS
#define NINJAMPLUS_AUDIO_DIAGNOSTICS 0
#endif

#if NINJAMPLUS_AUDIO_DIAGNOSTICS

#include <juce_audio_basics/juce_audio_basics.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <vector>

#if JUCE_WINDOWS
 #include <windows.h>
 #include <intrin.h>
#else
 #include <time.h>
#endif

class AudioBlockDiagnostics final : private juce::Thread
{
public:
    enum Stage { engineStart, engineEnd, metronomeEnd, numStages };

    struct Record
    {
        juce::int64 startTicks = 0;
        juce::int64 endTicks = 0;
        juce::int64 stageTicks[numStages] {};
        juce::uint64 cpuUnits = 0;
        double sampleRate = 0.0;
        int numSamples = 0;
        int intervalPosition = 0;
        int intervalLength = 0;
        float peak[2] {};       // Out 1/2, Out 3/4
        int subnormals[2] {};
        int invalid[2] {};      // NaN or infinity
        bool hostPlaying = false;
        bool engineRan = false;
    };

    AudioBlockDiagnostics() : juce::Thread("NINJAMplus audio log"), records(capacity) {}

    ~AudioBlockDiagnostics() override
    {
        signalThreadShouldExit();
        notify();
        stopThread(3000);
    }

    // Message thread / prepareToPlay. Plugin scans that never prepare create no file.
    void start()
    {
        if (!isThreadRunning())
            startThread(juce::Thread::Priority::low);
    }

    // Message thread. Written to the log only when it changes.
    void setContext(const juce::String& newContext)
    {
        const juce::ScopedLock lock(contextLock);
        context = newContext;
    }

    void noteTimer(double startMs, double endMs)
    {
        if (lastTimerStartMs > 0.0)
            raise(timerGapMaxMs, startMs - lastTimerStartMs);
        lastTimerStartMs = startMs;
        raise(timerDurationMaxMs, endMs - startMs);
    }

    void push(const Record& record) noexcept
    {
        const auto scope = fifo.write(1);
        if (scope.blockSize1 > 0)
            records[(size_t) scope.startIndex1] = record;
        else if (scope.blockSize2 > 0)
            records[(size_t) scope.startIndex2] = record;
        else
            dropped.fetch_add(1, std::memory_order_relaxed);
    }

    // CPU actually spent by the calling thread; time spent waiting is not included.
    static juce::uint64 threadCpuUnits() noexcept
    {
       #if JUCE_WINDOWS
        ULONG64 cycles = 0;
        QueryThreadCycleTime(GetCurrentThread(), &cycles);
        return (juce::uint64) cycles;
       #else
        timespec t {};
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
        return (juce::uint64) t.tv_sec * 1000000000ull + (juce::uint64) t.tv_nsec;
       #endif
    }

    class BlockScope
    {
    public:
        BlockScope(AudioBlockDiagnostics& ownerToUse, const juce::AudioBuffer<float>& bufferToUse, double sampleRate)
            : owner(ownerToUse), buffer(bufferToUse)
        {
            record.numSamples = buffer.getNumSamples();
            record.sampleRate = sampleRate;
            startCpu = threadCpuUnits();
            record.startTicks = juce::Time::getHighResolutionTicks();
        }

        ~BlockScope()
        {
            record.endTicks = juce::Time::getHighResolutionTicks();
            record.cpuUnits = threadCpuUnits() - startCpu;
            // Bit tests, because this thread runs with denormals treated as zero.
            for (int ch = 0; ch < 4; ++ch)
            {
                if (channels[ch] < 0 || channels[ch] >= buffer.getNumChannels())
                    continue;
                const float* data = buffer.getReadPointer(channels[ch]);
                const int pair = ch / 2;
                for (int i = 0; i < record.numSamples; ++i)
                {
                    juce::uint32 bits = 0;
                    std::memcpy(&bits, data + i, sizeof(bits));
                    bits &= 0x7fffffffu;
                    if (bits >= 0x7f800000u)
                        ++record.invalid[pair];
                    else if (bits != 0 && bits < 0x00800000u)
                        ++record.subnormals[pair];
                    else
                        record.peak[pair] = juce::jmax(record.peak[pair], std::abs(data[i]));
                }
            }
            owner.push(record);
        }

        void mark(Stage stage) noexcept { record.stageTicks[stage] = juce::Time::getHighResolutionTicks(); }
        void setOutputChannel(int slot, int bufferChannel) noexcept { channels[slot] = bufferChannel; }

        Record record;

    private:
        AudioBlockDiagnostics& owner;
        const juce::AudioBuffer<float>& buffer;
        juce::uint64 startCpu = 0;
        int channels[4] { -1, -1, -1, -1 };
        JUCE_DECLARE_NON_COPYABLE(BlockScope)
    };

    class TimerScope
    {
    public:
        explicit TimerScope(AudioBlockDiagnostics& o) : owner(o), startMs(juce::Time::getMillisecondCounterHiRes()) {}
        ~TimerScope() { owner.noteTimer(startMs, juce::Time::getMillisecondCounterHiRes()); }
    private:
        AudioBlockDiagnostics& owner;
        double startMs;
        JUCE_DECLARE_NON_COPYABLE(TimerScope)
    };

private:
    static constexpr int capacity = 16384;
    static constexpr double slowBudgetFraction = 0.20;
    static constexpr int maxSlowLinesPerSummary = 40;
    static constexpr juce::int64 maxFileBytes = 30 * 1024 * 1024;

    static void raise(std::atomic<double>& target, double value) noexcept
    {
        double current = target.load(std::memory_order_relaxed);
        while (value > current && !target.compare_exchange_weak(current, value, std::memory_order_relaxed)) {}
    }

    static double toMicros(juce::int64 ticks) { return juce::Time::highResolutionTicksToSeconds(ticks) * 1.0e6; }

    double cpuMicros(juce::uint64 units) const
    {
       #if JUCE_WINDOWS
        return cyclesPerMicro > 0.0 ? (double) units / cyclesPerMicro : 0.0;
       #else
        return (double) units / 1000.0;
       #endif
    }

    void calibrate()
    {
       #if JUCE_WINDOWS
        const double micros = toMicros(juce::Time::getHighResolutionTicks() - calibrationTicks);
        if (micros > 10000.0)
            cyclesPerMicro = (double) (__rdtsc() - calibrationCycles) / micros;
       #endif
    }

    static double processCpuSeconds()
    {
       #if JUCE_WINDOWS
        FILETIME created, exited, kernel, user;
        if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user))
            return 0.0;
        auto seconds = [](const FILETIME& t)
        {
            return (double) (((juce::uint64) t.dwHighDateTime << 32) | t.dwLowDateTime) * 1.0e-7;
        };
        return seconds(kernel) + seconds(user);
       #else
        timespec t {};
        clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t);
        return (double) t.tv_sec + (double) t.tv_nsec * 1.0e-9;
       #endif
    }

    void run() override
    {
       #if JUCE_WINDOWS
        calibrationTicks = juce::Time::getHighResolutionTicks();
        calibrationCycles = __rdtsc();
       #endif
        lastSummaryMs = juce::Time::getMillisecondCounterHiRes();
        lastProcessCpu = processCpuSeconds();
        while (!threadShouldExit())
        {
            wait(100);
            drain();
        }
        drain();
        summarise();
        flush();
    }

    void openFile()
    {
        if (stream != nullptr || openFailed)
            return;
        const auto folder = juce::File::getSpecialLocation(juce::File::userDocumentsDirectory)
                                .getChildFile("NINJAMplus Logs");
        folder.createDirectory();
        const auto file = folder.getNonexistentChildFile(
            "audio-" + juce::Time::getCurrentTime().formatted("%Y-%m-%d_%H-%M-%S"), ".txt", false);
        stream = file.createOutputStream();
        if (stream == nullptr)
        {
            openFailed = true;
            return;
        }
        stream->writeText("NINJAMplus audio timing log (test build)\n"
            "Host: " + juce::File::getSpecialLocation(juce::File::hostApplicationPath).getFileName()
            + " | OS: " + juce::SystemStats::getOperatingSystemName()
            + " | CPU: " + juce::SystemStats::getCpuModel()
            + " | logical cores: " + juce::String(juce::SystemStats::getNumCpus()) + "\n"
            "Times are microseconds. 'budget' is how long one block of audio lasts.\n"
            "wall = time inside NINJAMplus; cpu = part of it spent working (the rest was waiting or paused by the OS).\n"
            "stages: before / engine / metronome / after. gap = time since the previous block started.\n"
            "SLOW lines are blocks using over 20% of the budget.\n\n", false, false, nullptr);
    }

    void line(const juce::String& text)
    {
        if (stream == nullptr || stream->getPosition() > maxFileBytes)
            return;
        stream->writeText(juce::Time::getCurrentTime().formatted("%H:%M:%S ") + text + "\n", false, false, nullptr);
        needsFlush = true;
    }

    void flush()
    {
        if (stream != nullptr && needsFlush)
            stream->flush();
        needsFlush = false;
    }

    void drain()
    {
        calibrate();
        const int ready = fifo.getNumReady();
        if (ready > 0)
            openFile();

        juce::String currentContext;
        {
            const juce::ScopedLock lock(contextLock);
            currentContext = context;
        }
        if (stream != nullptr && currentContext != loggedContext)
        {
            loggedContext = currentContext;
            line("STATE " + currentContext);
        }

        {
            const auto scope = fifo.read(ready);
            scope.forEach([this](int index) { consume(records[(size_t) index]); });
        }

        if (juce::Time::getMillisecondCounterHiRes() - lastSummaryMs >= 10000.0)
            summarise();
        flush();
    }

    void consume(const Record& r)
    {
        const double wall = toMicros(r.endTicks - r.startTicks);
        const double budget = r.sampleRate > 0.0 ? r.numSamples * 1.0e6 / r.sampleRate : 0.0;
        const double gap = previousStartTicks != 0 ? toMicros(r.startTicks - previousStartTicks) : 0.0;
        previousStartTicks = r.startTicks;
        const double cpu = cpuMicros(r.cpuUnits);

        walls.push_back(wall);
        cpuTotal += cpu;
        budgetTotal += budget;
        gapMax = juce::jmax(gapMax, gap);
        minSamples = walls.size() == 1 ? r.numSamples : juce::jmin(minSamples, r.numSamples);
        maxSamples = walls.size() == 1 ? r.numSamples : juce::jmax(maxSamples, r.numSamples);
        sampleRate = r.sampleRate;
        if (!r.engineRan)
            ++engineSkips;
        for (int pair = 0; pair < 2; ++pair)
        {
            peak[pair] = juce::jmax(peak[pair], r.peak[pair]);
            subnormals[pair] += r.subnormals[pair];
            invalid[pair] += r.invalid[pair];
        }

        if (budget <= 0.0 || wall < budget * slowBudgetFraction)
            return;
        ++slowBlocks;
        if (wall >= budget)
            ++overBudget;
        if (++slowLines > maxSlowLinesPerSummary)
            return;

        juce::String stages;
        if (r.engineRan)
            stages << whole(toMicros(r.stageTicks[engineStart] - r.startTicks)) << " / "
                   << whole(toMicros(r.stageTicks[engineEnd] - r.stageTicks[engineStart])) << " / "
                   << whole(toMicros(r.stageTicks[metronomeEnd] - r.stageTicks[engineEnd])) << " / "
                   << whole(toMicros(r.endTicks - r.stageTicks[metronomeEnd]));
        else
            stages = "engine skipped";

        const double agoMs = toMicros(juce::Time::getHighResolutionTicks() - r.endTicks) / 1000.0;
        line("SLOW wall=" + whole(wall) + " cpu=" + whole(cpu) + " budget=" + whole(budget)
             + " (" + whole(wall * 100.0 / budget) + "%) stages=" + stages
             + " gap=" + whole(gap) + " samples=" + juce::String(r.numSamples)
             + " intervalPos=" + juce::String(r.intervalPosition) + "/" + juce::String(r.intervalLength)
             + " playing=" + (r.hostPlaying ? "yes" : "no")
             + " loggedAfterMs=" + whole(agoMs));
    }

    void summarise()
    {
        const double nowMs = juce::Time::getMillisecondCounterHiRes();
        const double elapsedSeconds = juce::jmax(0.001, (nowMs - lastSummaryMs) / 1000.0);
        const double processCpu = processCpuSeconds();
        const double hostCores = (processCpu - lastProcessCpu) / elapsedSeconds;
        lastSummaryMs = nowMs;
        lastProcessCpu = processCpu;
        const double timerDuration = timerDurationMaxMs.exchange(0.0, std::memory_order_relaxed);
        const double timerGap = timerGapMaxMs.exchange(0.0, std::memory_order_relaxed);
        const int lost = dropped.exchange(0, std::memory_order_relaxed);

        if (stream != nullptr)
        {
            juce::String text = "10s blocks=" + juce::String((int) walls.size());
            if (!walls.empty())
            {
                std::sort(walls.begin(), walls.end());
                auto percentile = [this](double p) { return whole(walls[(size_t) (p * (double) (walls.size() - 1))]); };
                text << " samples=" << minSamples << (minSamples != maxSamples ? "-" + juce::String(maxSamples) : juce::String())
                     << " rate=" << whole(sampleRate)
                     << " p50=" << percentile(0.5) << " p99=" << percentile(0.99) << " max=" << whole(walls.back())
                     << " cpuOfBudget=" << juce::String(budgetTotal > 0.0 ? cpuTotal * 100.0 / budgetTotal : 0.0, 2) << "%"
                     << " slow=" << slowBlocks << " overBudget=" << overBudget
                     << " gapMax=" << whole(gapMax) << " engineSkips=" << engineSkips
                     << " peak12=" << juce::String(peak[0], 4) << " peak34=" << juce::String(peak[1], 4)
                     << " tiny12=" << subnormals[0] << " tiny34=" << subnormals[1]
                     << " bad12=" << invalid[0] << " bad34=" << invalid[1];
            }
            text << " | uiTimerMaxMs=" << juce::String(timerDuration, 1) << " uiTimerGapMs=" << juce::String(timerGap, 1)
                 << " hostCores=" << juce::String(hostCores, 2);
            if (lost > 0)
                text << " recordsLost=" << lost;
            line(text);
        }

        walls.clear();
        cpuTotal = budgetTotal = gapMax = 0.0;
        slowBlocks = overBudget = engineSkips = slowLines = 0;
        for (int pair = 0; pair < 2; ++pair)
        {
            peak[pair] = 0.0f;
            subnormals[pair] = invalid[pair] = 0;
        }
    }

    static juce::String whole(double value) { return juce::String((juce::int64) (value + 0.5)); }

    juce::AbstractFifo fifo { capacity };
    std::vector<Record> records;
    std::atomic<int> dropped { 0 };
    std::atomic<double> timerDurationMaxMs { 0.0 };
    std::atomic<double> timerGapMaxMs { 0.0 };
    double lastTimerStartMs = 0.0;
    juce::CriticalSection contextLock;
    juce::String context;

    // Writer thread only.
    std::unique_ptr<juce::FileOutputStream> stream;
    bool openFailed = false, needsFlush = false;
    juce::String loggedContext;
    std::vector<double> walls;
    double cpuTotal = 0.0, budgetTotal = 0.0, gapMax = 0.0, sampleRate = 0.0;
    double lastSummaryMs = 0.0, lastProcessCpu = 0.0;
    juce::int64 previousStartTicks = 0;
    int minSamples = 0, maxSamples = 0;
    int slowBlocks = 0, overBudget = 0, engineSkips = 0, slowLines = 0;
    float peak[2] {};
    juce::int64 subnormals[2] {}, invalid[2] {};
   #if JUCE_WINDOWS
    juce::int64 calibrationTicks = 0;
    unsigned __int64 calibrationCycles = 0;
    double cyclesPerMicro = 0.0;
   #endif

    JUCE_DECLARE_NON_COPYABLE(AudioBlockDiagnostics)
};

#endif
