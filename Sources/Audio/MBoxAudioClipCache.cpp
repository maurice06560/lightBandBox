#include "MBoxAudioClipCache.h"
#include "../Model/MBoxTypes.h"

#include <cstring>

namespace
{
    // Opens a WAV reader and checks the format. Returns nullptr and sets error on failure.
    std::unique_ptr<juce::AudioFormatReader> createSupportedWavReader (const juce::File& file, juce::String& error)
    {
        if (! file.existsAsFile())
        {
            error = "File not found: " + file.getFullPathName();
            return nullptr;
        }

        juce::WavAudioFormat wavFormat;
        std::unique_ptr<juce::AudioFormatReader> reader (wavFormat.createReaderFor (file.createInputStream().release(), true));

        if (reader == nullptr)
        {
            error = "Not a WAV file: " + file.getFullPathName();
            return nullptr;
        }

        if (! juce::exactlyEqual (reader->sampleRate, supportedSampleRate) || reader->bitsPerSample != 16
            || reader->numChannels != 2 || reader->usesFloatingPointData)
        {
            error = "Unsupported WAV format (" + juce::String (reader->sampleRate, 0) + " Hz, "
                  + juce::String (reader->bitsPerSample) + "-bit, " + juce::String (reader->numChannels)
                  + " channels): only 44100 Hz, 16-bit stereo files are supported: " + file.getFullPathName();
            return nullptr;
        }

        return reader;
    }

    // The file position of a WAV's sample data (after the "data" chunk's header), -1 when not found
    juce::int64 findWavDataChunk (const juce::File& file)
    {
        juce::FileInputStream stream (file);

        if (! stream.openedOk())
            return -1;

        char id[4] {};
        stream.read (id, 4);

        if (std::memcmp (id, "RIFF", 4) != 0 && std::memcmp (id, "RF64", 4) != 0)
            return -1;

        stream.readInt();
        stream.read (id, 4);

        if (std::memcmp (id, "WAVE", 4) != 0)
            return -1;

        while (! stream.isExhausted())
        {
            if (stream.read (id, 4) != 4)
                return -1;

            const auto size = (juce::int64) (juce::uint32) stream.readInt();

            if (std::memcmp (id, "data", 4) == 0)
                return stream.getPosition();

            // Chunks are padded to an even size
            if (! stream.setPosition (stream.getPosition() + size + (size & 1)))
                return -1;
        }

        return -1;
    }
}

//==============================================================================
juce::Result readSupportedWavLength (const juce::File& file, std::int64_t& lengthInFrames)
{
    juce::String error;
    auto reader = createSupportedWavReader (file, error);

    if (reader == nullptr)
        return juce::Result::fail (error);

    lengthInFrames = reader->lengthInSamples;
    return juce::Result::ok();
}

//==============================================================================
MBoxAudioClipCache::MBoxAudioClipCache (bool mapFiles) : m_mapFiles (mapFiles) {}

std::shared_ptr<const MBoxAudioClip> MBoxAudioClipCache::getOrLoad (const juce::File& file, juce::String& error,
                                                                     const std::function<bool()>& shouldCancel)
{
    const auto key = file.getFullPathName();

    {
        const juce::ScopedLock lock (m_lock);

        if (auto it = m_clips.find (key); it != m_clips.end())
            return it->second;
    }

    // Loaded outside the lock so several files load in parallel. Two threads asking for the
    // same new file both load it; the first one stored wins.
    auto clip = m_mapFiles ? map (file, error) : decode (file, error, shouldCancel);

    if (clip == nullptr)
        return nullptr;

    const juce::ScopedLock lock (m_lock);
    return m_clips.emplace (key, std::move (clip)).first->second;
}

//==============================================================================
// Reads the file in blocks. JUCE returns integer samples left-justified in 32 bits, so a
// 16-bit sample is the top 16 bits.
//==============================================================================
std::shared_ptr<const MBoxAudioClip> MBoxAudioClipCache::decode (const juce::File& file, juce::String& error,
                                                                 const std::function<bool()>& shouldCancel)
{
    auto reader = createSupportedWavReader (file, error);

    if (reader == nullptr)
        return nullptr;

    auto clip = std::make_shared<MBoxAudioClip>();
    clip->m_file = file;
    clip->m_numFrames = reader->lengthInSamples;
    clip->m_samples.resize ((size_t) clip->m_numFrames * 2);

    constexpr int blockSize = 65536;
    juce::HeapBlock<int> left (blockSize), right (blockSize);
    int* channels[] = { left.get(), right.get() };

    for (std::int64_t start = 0; start < clip->m_numFrames; start += blockSize)
    {
        if (shouldCancel && shouldCancel())
            return nullptr;

        const auto numFrames = (int) juce::jmin ((std::int64_t) blockSize, clip->m_numFrames - start);

        if (! reader->read (channels, 2, start, numFrames, false))
        {
            error = "Failed to read " + file.getFullPathName();
            return nullptr;
        }

        auto* destination = clip->m_samples.data() + start * 2;

        for (int i = 0; i < numFrames; ++i)
        {
            destination[i * 2]     = (std::int16_t) (left[i] >> 16);
            destination[i * 2 + 1] = (std::int16_t) (right[i] >> 16);
        }
    }

    return clip;
}

//==============================================================================
// Maps the sample data in place: 16-bit little-endian interleaved stereo is the clip's layout
//==============================================================================
std::shared_ptr<const MBoxAudioClip> MBoxAudioClipCache::map (const juce::File& file, juce::String& error)
{
   #if JUCE_BIG_ENDIAN
    #error "Mapped WAV samples are little-endian"
   #endif

    std::int64_t numFrames = 0;

    if (const auto result = readSupportedWavLength (file, numFrames); result.failed())
    {
        error = result.getErrorMessage();
        return nullptr;
    }

    auto clip = std::make_shared<MBoxAudioClip>();
    clip->m_file = file;

    if (numFrames <= 0)
        return clip;

    const auto dataStart = findWavDataChunk (file);
    const auto dataBytes = numFrames * 2 * (juce::int64) sizeof (std::int16_t);

    if (dataStart < 0 || (dataStart & 1) != 0)
    {
        error = "No sample data found in " + file.getFullPathName();
        return nullptr;
    }

    // A truncated file: mapping past its end would fault when read
    if (dataStart + dataBytes > file.getSize())
    {
        error = "Truncated WAV file (shorter than its header says): " + file.getFullPathName();
        return nullptr;
    }

    auto mapping = std::make_shared<const juce::MemoryMappedFile> (file, juce::Range<juce::int64> (dataStart, dataStart + dataBytes),
                                                                   juce::MemoryMappedFile::readOnly, false);

    if (mapping->getData() == nullptr || mapping->getRange().getEnd() < dataStart + dataBytes)
    {
        error = "Failed to map " + file.getFullPathName();
        return nullptr;
    }

    clip->m_numFrames = numFrames;
    clip->m_mappedSamples = reinterpret_cast<const std::int16_t*> (static_cast<const char*> (mapping->getData())
                                                                   + (dataStart - mapping->getRange().getStart()));
    clip->m_mapping = std::move (mapping);
    return clip;
}

void MBoxAudioClipCache::retainOnly (const juce::Array<juce::File>& files)
{
    const juce::ScopedLock lock (m_lock);

    for (auto it = m_clips.begin(); it != m_clips.end();)
    {
        if (files.contains (juce::File (it->first)))
            ++it;
        else
            it = m_clips.erase (it);
    }
}

std::size_t MBoxAudioClipCache::getTotalSizeInBytes() const
{
    const juce::ScopedLock lock (m_lock);
    std::size_t total = 0;

    for (const auto& [path, clip] : m_clips)
        total += clip->getSizeInBytes();

    return total;
}

std::size_t MBoxAudioClipCache::getMappedSizeInBytes() const
{
    const juce::ScopedLock lock (m_lock);
    std::size_t total = 0;

    for (const auto& [path, clip] : m_clips)
        total += clip->getMappedSizeInBytes();

    return total;
}
