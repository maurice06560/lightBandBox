#pragma once

#include <juce_audio_formats/juce_audio_formats.h>

#include <map>
#include <memory>
#include <vector>

//==============================================================================
// Reads a WAV header and checks it's a supported file: 44100 Hz, 16-bit integer PCM, stereo.
// On success, sets lengthInFrames.
//==============================================================================
juce::Result readSupportedWavLength (const juce::File& file, std::int64_t& lengthInFrames);

//==============================================================================
// A WAV file's samples as interleaved 16-bit stereo (left, right, left...), which halves the
// memory use compared to floats. Either decoded into memory (m_samples), or mapped: read where
// they are in the file (the system's file cache holds the pages it reads, and can drop them
// again: nothing is held for the whole playlist). Immutable once loaded.
//==============================================================================
struct MBoxAudioClip
{
    juce::File m_file;
    std::vector<std::int16_t> m_samples;                          // decoded (empty when mapped)
    std::shared_ptr<const juce::MemoryMappedFile> m_mapping;      // mapped: the file's sample data
    const std::int16_t* m_mappedSamples { nullptr };              // the first sample in the mapping
    std::int64_t m_numFrames { 0 };

    // The samples (m_numFrames * 2 values), wherever they are. Reading mapped samples may wait
    // for the disk: only off the audio thread (the pre-render workers).
    const std::int16_t* getSamples() const noexcept  { return m_mappedSamples != nullptr ? m_mappedSamples : m_samples.data(); }
    bool isMapped() const noexcept                    { return m_mappedSamples != nullptr; }

    // The memory the clip holds itself (0 when mapped), and the size of its mapped samples
    std::size_t getSizeInBytes() const noexcept        { return m_samples.size() * sizeof (std::int16_t); }
    std::size_t getMappedSizeInBytes() const noexcept  { return isMapped() ? (std::size_t) m_numFrames * 2 * sizeof (std::int16_t) : 0; }
};

//==============================================================================
// Loads each WAV file once and shares it between every song using it: decoded into memory, or
// (setMapFiles) memory-mapped. getOrLoad() can be called from several loader threads at once.
// Clips are shared_ptrs: a clip stays alive as long as a song player uses it, even after the
// cache drops it.
//
// Mapping (for the pre-render workers, which alone read the samples then): a load only checks
// the header, nothing is decoded or held. A file found shorter than its header says fails to
// load. Once mapped, a file removed or renamed keeps its mapping (macOS, Linux); on Windows a
// mapped file (and its folders) can't be removed or renamed, which is why MBoxCoreAudio maps
// by default only on macOS and Linux. A file truncated by another program while mapped would
// fault the thread reading it.
//==============================================================================
class MBoxAudioClipCache
{
public:
    explicit MBoxAudioClipCache (bool mapFiles = false);

    // Before any load: map the files instead of decoding them
    void setMapFiles (bool mapFiles) noexcept  { m_mapFiles = mapFiles; }
    bool getMapFiles() const noexcept          { return m_mapFiles; }

    // Returns the decoded file, decoding it on first use (on the calling thread). Returns
    // nullptr and sets error when the file can't be read or isn't a supported WAV.
    // A cancelled load (shouldCancel returning true) also returns nullptr.
    std::shared_ptr<const MBoxAudioClip> getOrLoad (const juce::File& file, juce::String& error,
                                                     const std::function<bool()>& shouldCancel = {});

    // Drops every clip not in the given list, so a new playlist doesn't keep the old one's audio
    void retainOnly (const juce::Array<juce::File>& files);

    // The memory the cached clips hold (decoded samples: 0 for mapped clips), and the size of
    // the mapped ones' samples
    std::size_t getTotalSizeInBytes() const;
    std::size_t getMappedSizeInBytes() const;

private:
    std::shared_ptr<const MBoxAudioClip> decode (const juce::File& file, juce::String& error,
                                                 const std::function<bool()>& shouldCancel);
    std::shared_ptr<const MBoxAudioClip> map (const juce::File& file, juce::String& error);

    bool m_mapFiles { false };

    mutable juce::CriticalSection m_lock;
    std::map<juce::String, std::shared_ptr<const MBoxAudioClip>> m_clips;  // keyed by full path

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (MBoxAudioClipCache)
};
