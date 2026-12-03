#include "MBoxAnalysisJson.h"

#include <cmath>
#include <cstring>

namespace
{
    juce::var makeObject()  { return juce::var (new juce::DynamicObject()); }

    void set (juce::var& object, const juce::Identifier& name, const juce::var& value)
    {
        object.getDynamicObject()->setProperty (name, value);
    }

    juce::var string (const std::string& text)  { return juce::var (juce::String (text)); }

    // Reads the properties of a JSON object strictly: wrong types and unknown keys fail
    class Reader
    {
    public:
        Reader (const juce::var& json, juce::String what)
            : m_json (json), m_what (std::move (what))
        {
            if (! json.isObject())
                fail ("must be an object");
        }

        bool has (const char* name) const
        {
            return m_json.isObject() && m_json.getDynamicObject()->hasProperty (name);
        }

        void string (const char* name, std::string& value, bool required = false)
        {
            if (const auto* item = find (name, required))
            {
                if (item->isString())
                    value = item->toString().toStdString();
                else
                    fail (juce::String (name) + " must be a string");
            }
        }

        void number (const char* name, double& value, bool required = false)
        {
            if (const auto* item = find (name, required))
            {
                if (item->isInt() || item->isInt64() || item->isDouble())
                    value = (double) *item;
                else
                    fail (juce::String (name) + " must be a number");
            }
        }

        template <typename Int>
        void integer (const char* name, Int& value, bool required = false)
        {
            if (const auto* item = find (name, required))
            {
                if (item->isInt() || item->isInt64() || (item->isDouble() && std::floor ((double) *item) == (double) *item))
                    value = (Int) (juce::int64) *item;
                else
                    fail (juce::String (name) + " must be an integer");
            }
        }

        void boolean (const char* name, bool& value, bool required = false)
        {
            if (const auto* item = find (name, required))
            {
                if (item->isBool())
                    value = (bool) *item;
                else
                    fail (juce::String (name) + " must be true or false");
            }
        }

        template <typename Enum>
        void enumeration (const char* name, Enum& value, bool required = false)
        {
            std::string text;
            const auto present = has (name);
            string (name, text, required);

            if (present && m_result.wasOk() && ! fromString (text, value))
                fail ("unknown " + juce::String (name) + " \"" + juce::String (text) + "\"");
        }

        const juce::Array<juce::var>* array (const char* name, bool required = false)
        {
            if (const auto* item = find (name, required))
            {
                if (item->isArray())
                    return item->getArray();

                fail (juce::String (name) + " must be an array");
            }

            return nullptr;
        }

        const juce::var* object (const char* name, bool required = false)
        {
            if (const auto* item = find (name, required))
            {
                if (item->isObject())
                    return item;

                fail (juce::String (name) + " must be an object");
            }

            return nullptr;
        }

        // Ignores a key without reading it (read-only fields written by toJson)
        void skip (const char* name)  { m_seen.add (name); }

        void fail (const juce::String& message)
        {
            if (m_result.wasOk())
                m_result = juce::Result::fail (m_what + ": " + message);
        }

        void merge (const juce::Result& result)
        {
            if (result.failed() && m_result.wasOk())
                m_result = result;
        }

        juce::Result finish()
        {
            if (m_result.wasOk() && m_json.isObject())
                for (const auto& property : m_json.getDynamicObject()->getProperties())
                    if (! m_seen.contains (property.name.toString()))
                        fail ("unknown key \"" + property.name.toString() + "\"");

            return m_result;
        }

    private:
        const juce::var* find (const char* name, bool required)
        {
            m_seen.add (name);

            if (! has (name))
            {
                if (required)
                    fail (juce::String ("missing ") + name);

                return nullptr;
            }

            const auto* item = m_json.getDynamicObject()->getProperties().getVarPointer (name);

            // null reads as "not given"
            if (item != nullptr && item->isVoid())
            {
                if (required)
                    fail (juce::String ("missing ") + name);

                return nullptr;
            }

            return item;
        }

        const juce::var& m_json;
        juce::String m_what;
        juce::StringArray m_seen;
        juce::Result m_result { juce::Result::ok() };
    };

    bool isPowerOfTwo (int value)  { return value > 0 && (value & (value - 1)) == 0; }

    bool usesFft (MBoxAnalysisAlgorithmType type)
    {
        return type == MBoxAnalysisAlgorithmType::FrequencyBand || type == MBoxAnalysisAlgorithmType::Spectral;
    }

    juce::var toJsonArray (const std::vector<std::int64_t>& ids)
    {
        juce::Array<juce::var> array;

        for (auto id : ids)
            array.add ((juce::int64) id);

        return array;
    }

    // Every enum and type of a list of results, as an array
    template <typename T, typename Function>
    juce::var mapArray (const std::vector<T>& items, Function&& convert)
    {
        juce::Array<juce::var> array;

        for (const auto& item : items)
            array.add (convert (item));

        return array;
    }
}

namespace MBoxAnalysisJson
{
    juce::var number (double value)
    {
        return std::isfinite (value) ? juce::var (value) : juce::var();
    }

    juce::var number (const std::optional<double>& value)
    {
        return value.has_value() ? number (*value) : juce::var();
    }

    juce::var number (const std::optional<std::int64_t>& value)
    {
        return value.has_value() ? juce::var ((juce::int64) *value) : juce::var();
    }

    juce::String toCompactString (const juce::var& json)
    {
        return juce::JSON::toString (json, juce::JSON::FormatOptions {}.withSpacing (juce::JSON::Spacing::none).withMaxDecimalPlaces (9));
    }

    //==========================================================================
    // Profiles
    //==========================================================================
    juce::var toJson (const MBoxAnalysisAlgorithmParameters& p, MBoxAnalysisAlgorithmType type)
    {
        auto json = makeObject();

        switch (type)
        {
            case MBoxAnalysisAlgorithmType::FFT:
                set (json, "overlap", p.m_fftOverlap);
                break;
            case MBoxAnalysisAlgorithmType::Pitch:
            case MBoxAnalysisAlgorithmType::Harmonic:
                set (json, "minHz", p.m_pitchMinHz);
                set (json, "maxHz", p.m_pitchMaxHz);
                set (json, "confidence", p.m_pitchConfidence);

                if (type == MBoxAnalysisAlgorithmType::Harmonic)
                    set (json, "harmonicCount", p.m_harmonicCount);
                break;
            case MBoxAnalysisAlgorithmType::Transient:
                set (json, "sensitivity", p.m_transientSensitivity);
                set (json, "minSeparation", p.m_transientMinSeparation);
                break;
            case MBoxAnalysisAlgorithmType::NoiseFloor:
                set (json, "silenceThresholdDbfs", p.m_silenceThresholdDbfs);
                set (json, "minQuietSeconds", p.m_minQuietSeconds);
                break;
            case MBoxAnalysisAlgorithmType::TruePeak:
                set (json, "oversampling", p.m_truePeakOversampling);
                break;
            case MBoxAnalysisAlgorithmType::Level:
                set (json, "clipThresholdDbfs", p.m_clipThresholdDbfs);
                break;
            case MBoxAnalysisAlgorithmType::Spectral:
                set (json, "rolloffFraction", p.m_rolloffFraction);
                break;
            case MBoxAnalysisAlgorithmType::FrequencyBand:
            case MBoxAnalysisAlgorithmType::Loudness:
            case MBoxAnalysisAlgorithmType::DynamicRange:
            case MBoxAnalysisAlgorithmType::Stereo:
            case MBoxAnalysisAlgorithmType::CrossTrack:
                break;
        }

        return json;
    }

    juce::Result parametersFromJson (const juce::var& json, MBoxAnalysisAlgorithmType type, MBoxAnalysisAlgorithmParameters& p)
    {
        if (json.isVoid())
            return juce::Result::ok();

        Reader reader (json, juce::String (toString (type)) + " parameters");

        switch (type)
        {
            case MBoxAnalysisAlgorithmType::FFT:
                reader.number ("overlap", p.m_fftOverlap);
                break;
            case MBoxAnalysisAlgorithmType::Pitch:
            case MBoxAnalysisAlgorithmType::Harmonic:
                reader.number ("minHz", p.m_pitchMinHz);
                reader.number ("maxHz", p.m_pitchMaxHz);
                reader.number ("confidence", p.m_pitchConfidence);

                if (type == MBoxAnalysisAlgorithmType::Harmonic)
                    reader.integer ("harmonicCount", p.m_harmonicCount);
                break;
            case MBoxAnalysisAlgorithmType::Transient:
                reader.number ("sensitivity", p.m_transientSensitivity);
                reader.number ("minSeparation", p.m_transientMinSeparation);
                break;
            case MBoxAnalysisAlgorithmType::NoiseFloor:
                reader.number ("silenceThresholdDbfs", p.m_silenceThresholdDbfs);
                reader.number ("minQuietSeconds", p.m_minQuietSeconds);
                break;
            case MBoxAnalysisAlgorithmType::TruePeak:
                reader.integer ("oversampling", p.m_truePeakOversampling);
                break;
            case MBoxAnalysisAlgorithmType::Level:
                reader.number ("clipThresholdDbfs", p.m_clipThresholdDbfs);
                break;
            case MBoxAnalysisAlgorithmType::Spectral:
                reader.number ("rolloffFraction", p.m_rolloffFraction);
                break;
            case MBoxAnalysisAlgorithmType::FrequencyBand:
            case MBoxAnalysisAlgorithmType::Loudness:
            case MBoxAnalysisAlgorithmType::DynamicRange:
            case MBoxAnalysisAlgorithmType::Stereo:
            case MBoxAnalysisAlgorithmType::CrossTrack:
                break;
        }

        return reader.finish();
    }

    juce::var toJson (const MBoxFrequencyBand& band)
    {
        auto json = makeObject();

        if (band.m_bandId != 0)
            set (json, "bandId", (juce::int64) band.m_bandId);

        set (json, "name", string (band.m_name));
        set (json, "minHz", band.m_minFrequency);
        set (json, "maxHz", band.m_maxFrequency);
        return json;
    }

    juce::var toJson (const MBoxAnalysisAlgorithmConfiguration& a)
    {
        auto json = makeObject();

        if (a.m_algorithmConfigurationId != 0)
            set (json, "algorithmConfigurationId", (juce::int64) a.m_algorithmConfigurationId);

        set (json, "type", toString (a.m_algorithmType));
        set (json, "enabled", a.m_enabled);
        set (json, "windowSeconds", a.m_windowSeconds);
        set (json, "hopSeconds", a.m_hopSeconds);
        set (json, "fftSize", a.m_fftSize);
        set (json, "windowFunction", toString (a.m_windowFunction));
        set (json, "parameters", toJson (a.m_parameters, a.m_algorithmType));

        if (! a.m_frequencyBands.empty())
            set (json, "frequencyBands", mapArray (a.m_frequencyBands, [] (const auto& b) { return toJson (b); }));

        return json;
    }

    juce::Result fromJson (const juce::var& json, MBoxAnalysisAlgorithmConfiguration& a)
    {
        Reader reader (json, "algorithm");
        reader.integer ("algorithmConfigurationId", a.m_algorithmConfigurationId);
        reader.enumeration ("type", a.m_algorithmType, true);
        reader.boolean ("enabled", a.m_enabled);
        reader.number ("windowSeconds", a.m_windowSeconds);
        reader.number ("hopSeconds", a.m_hopSeconds);
        reader.integer ("fftSize", a.m_fftSize);
        reader.enumeration ("windowFunction", a.m_windowFunction);

        if (const auto* parameters = reader.object ("parameters"))
            reader.merge (parametersFromJson (*parameters, a.m_algorithmType, a.m_parameters));

        if (const auto* bands = reader.array ("frequencyBands"))
        {
            a.m_frequencyBands.clear();

            for (const auto& item : *bands)
            {
                MBoxFrequencyBand band;
                Reader bandReader (item, "frequency band");
                bandReader.integer ("bandId", band.m_bandId);
                bandReader.string ("name", band.m_name, true);
                bandReader.number ("minHz", band.m_minFrequency, true);
                bandReader.number ("maxHz", band.m_maxFrequency, true);
                reader.merge (bandReader.finish());
                a.m_frequencyBands.push_back (band);
            }
        }

        return reader.finish();
    }

    juce::var toJson (const MBoxAnalysisProfile& p)
    {
        auto json = makeObject();
        set (json, "profileId", (juce::int64) p.m_profileId);
        set (json, "version", p.m_version);
        set (json, "key", string (p.m_key));
        set (json, "name", string (p.m_name));
        set (json, "description", string (p.m_description));
        set (json, "instrumentType", toString (p.m_instrumentType));
        set (json, "applicableAnalysisPoints", mapArray (p.m_applicableAnalysisPoints, [] (auto point) { return juce::var (toString (point)); }));
        set (json, "algorithms", mapArray (p.m_algorithmConfigurations, [] (const auto& a) { return toJson (a); }));
        set (json, "builtIn", p.m_builtIn);
        set (json, "createdAt", string (p.m_createdAt));
        return json;
    }

    juce::Result fromJson (const juce::var& json, MBoxAnalysisProfile& p)
    {
        Reader reader (json, "profile");
        reader.integer ("profileId", p.m_profileId);
        reader.integer ("version", p.m_version);
        reader.string ("key", p.m_key);
        reader.string ("name", p.m_name, true);
        reader.string ("description", p.m_description);
        reader.enumeration ("instrumentType", p.m_instrumentType, true);
        reader.boolean ("builtIn", p.m_builtIn);
        reader.string ("createdAt", p.m_createdAt);

        if (const auto* points = reader.array ("applicableAnalysisPoints", true))
        {
            p.m_applicableAnalysisPoints.clear();

            for (const auto& item : *points)
            {
                MBoxAnalysisPoint point;

                if (! item.isString() || ! fromString (item.toString().toStdString(), point))
                    reader.fail ("unknown analysis point " + item.toString());
                else
                    p.m_applicableAnalysisPoints.push_back (point);
            }
        }

        if (const auto* algorithms = reader.array ("algorithms", true))
        {
            p.m_algorithmConfigurations.clear();

            for (const auto& item : *algorithms)
            {
                MBoxAnalysisAlgorithmConfiguration algorithm;
                reader.merge (fromJson (item, algorithm));
                p.m_algorithmConfigurations.push_back (std::move (algorithm));
            }
        }

        if (const auto* bands = reader.array ("frequencyBands"))
        {
            MBoxAnalysisAlgorithmConfiguration holder;
            auto bandJson = makeObject();
            set (bandJson, "type", "frequencyBand");
            set (bandJson, "frequencyBands", *bands);
            reader.merge (fromJson (bandJson, holder));

            for (auto& algorithm : p.m_algorithmConfigurations)
                if (algorithm.m_algorithmType == MBoxAnalysisAlgorithmType::FrequencyBand && algorithm.m_frequencyBands.empty())
                    algorithm.m_frequencyBands = holder.m_frequencyBands;
        }

        return reader.finish();
    }

    juce::Result validate (const MBoxAnalysisProfile& p, double sampleRate)
    {
        auto fail = [&] (const juce::String& message) { return juce::Result::fail ("Profile \"" + juce::String (p.m_name) + "\": " + message); };
        const auto nyquist = sampleRate / 2.0;

        if (juce::String (p.m_name).trim().isEmpty())
            return juce::Result::fail ("A profile needs a name");

        if (p.m_applicableAnalysisPoints.empty())
            return fail ("no applicable analysis point");

        if (p.m_algorithmConfigurations.empty())
            return fail ("no algorithm");

        std::vector<int> fftSizes;

        for (const auto& a : p.m_algorithmConfigurations)
            if (a.m_algorithmType == MBoxAnalysisAlgorithmType::FFT && a.m_enabled)
                fftSizes.push_back (a.m_fftSize);

        for (const auto& a : p.m_algorithmConfigurations)
        {
            const juce::String name (toString (a.m_algorithmType));
            const auto& q = a.m_parameters;

            if (a.m_algorithmType == MBoxAnalysisAlgorithmType::CrossTrack)
                return fail ("crossTrack algorithms belong to cross-track configurations, not profiles");

            if (a.m_windowSeconds < 0.0 || a.m_windowSeconds > 30.0 || a.m_hopSeconds < 0.0 || a.m_hopSeconds > 30.0)
                return fail (name + ": window and hop must be between 0 and 30 s");

            if (a.m_algorithmType == MBoxAnalysisAlgorithmType::FFT)
            {
                if (! isPowerOfTwo (a.m_fftSize) || a.m_fftSize < 256 || a.m_fftSize > 32768)
                    return fail ("fft: fftSize must be a power of two from 256 to 32768");

                if (q.m_fftOverlap < 0.0 || q.m_fftOverlap > 0.95)
                    return fail ("fft: overlap must be between 0 and 0.95");
            }

            if (a.m_enabled && usesFft (a.m_algorithmType))
            {
                if (fftSizes.empty())
                    return fail (name + " needs an enabled fft algorithm in the profile");

                if (a.m_fftSize != 0 && std::find (fftSizes.begin(), fftSizes.end(), a.m_fftSize) == fftSizes.end())
                    return fail (name + ": no enabled fft of size " + juce::String (a.m_fftSize));
            }

            if (a.m_algorithmType == MBoxAnalysisAlgorithmType::FrequencyBand && a.m_enabled && a.m_frequencyBands.empty())
                return fail ("frequencyBand: no band");

            for (const auto& band : a.m_frequencyBands)
            {
                if (juce::String (band.m_name).trim().isEmpty())
                    return fail ("a frequency band has no name");

                if (! (band.m_minFrequency >= 0.0 && band.m_minFrequency < band.m_maxFrequency && band.m_maxFrequency <= nyquist))
                    return fail ("band " + juce::String (band.m_name) + " must have 0 <= min < max <= " + juce::String (nyquist) + " Hz");
            }

            if (a.m_algorithmType == MBoxAnalysisAlgorithmType::Pitch || a.m_algorithmType == MBoxAnalysisAlgorithmType::Harmonic)
            {
                if (! (q.m_pitchMinHz >= 20.0 && q.m_pitchMinHz < q.m_pitchMaxHz && q.m_pitchMaxHz <= 5000.0))
                    return fail (name + ": pitch range must be within 20 to 5000 Hz, min < max");

                if (q.m_pitchConfidence < 0.0 || q.m_pitchConfidence > 1.0)
                    return fail (name + ": confidence must be between 0 and 1");

                if (q.m_harmonicCount < 2 || q.m_harmonicCount > 32)
                    return fail (name + ": harmonicCount must be between 2 and 32");
            }

            if (q.m_transientSensitivity < 0.0 || q.m_transientSensitivity > 1.0 || q.m_transientMinSeparation < 0.005 || q.m_transientMinSeparation > 2.0)
                return fail ("transient: sensitivity 0 to 1, minSeparation 0.005 to 2 s");

            if (q.m_silenceThresholdDbfs < -120.0 || q.m_silenceThresholdDbfs > 0.0 || q.m_minQuietSeconds < 0.05 || q.m_minQuietSeconds > 10.0)
                return fail ("noiseFloor: silenceThresholdDbfs -120 to 0, minQuietSeconds 0.05 to 10");

            if (q.m_truePeakOversampling != 2 && q.m_truePeakOversampling != 4 && q.m_truePeakOversampling != 8)
                return fail ("truePeak: oversampling must be 2, 4 or 8");

            if (q.m_clipThresholdDbfs < -24.0 || q.m_clipThresholdDbfs > 0.0)
                return fail ("level: clipThresholdDbfs must be between -24 and 0");

            if (q.m_rolloffFraction <= 0.0 || q.m_rolloffFraction >= 1.0)
                return fail ("spectral: rolloffFraction must be between 0 and 1");
        }

        return juce::Result::ok();
    }

    //==========================================================================
    // Configuration
    //==========================================================================
    juce::var toJson (const MBoxAnalysisAggregationConfiguration& a)
    {
        auto json = makeObject();
        set (json, "mode", toString (a.m_mode));
        set (json, "interval", a.m_interval);
        set (json, "unit", toString (a.m_unit));
        set (json, "storeScalarMeasurements", a.m_storeScalarMeasurements);
        set (json, "storeFrequencyBands", a.m_storeFrequencyBands);
        set (json, "storeFullSpectrum", a.m_storeFullSpectrum);
        return json;
    }

    juce::Result fromJson (const juce::var& json, MBoxAnalysisAggregationConfiguration& a)
    {
        Reader reader (json, "aggregation");
        reader.enumeration ("mode", a.m_mode, true);
        reader.number ("interval", a.m_interval);
        reader.enumeration ("unit", a.m_unit);
        reader.boolean ("storeScalarMeasurements", a.m_storeScalarMeasurements);
        reader.boolean ("storeFrequencyBands", a.m_storeFrequencyBands);
        reader.boolean ("storeFullSpectrum", a.m_storeFullSpectrum);
        return reader.finish();
    }

    juce::var toJson (const MBoxAnalysisTapConfiguration& t)
    {
        auto json = makeObject();
        set (json, "tapId", (juce::int64) t.m_tapId);
        set (json, "sourceType", toString (t.m_sourceType));
        set (json, "trackId", t.m_trackId);
        set (json, "bus", t.m_bus);
        set (json, "analysisPoint", toString (t.m_analysisPoint));
        set (json, "instrumentType", toString (t.m_instrumentType));
        set (json, "profileId", (juce::int64) t.m_profileId);
        set (json, "profileVersion", t.m_profileVersion);
        set (json, "enabled", t.m_enabled);
        set (json, "sourceName", string (t.m_sourceName));
        return json;
    }

    juce::Result fromJson (const juce::var& json, MBoxAnalysisTapConfiguration& t)
    {
        Reader reader (json, "tap");
        reader.integer ("tapId", t.m_tapId);
        reader.enumeration ("sourceType", t.m_sourceType, true);
        reader.integer ("trackId", t.m_trackId);
        reader.integer ("bus", t.m_bus);
        reader.enumeration ("analysisPoint", t.m_analysisPoint, true);
        reader.enumeration ("instrumentType", t.m_instrumentType);
        reader.integer ("profileId", t.m_profileId);
        reader.integer ("profileVersion", t.m_profileVersion);
        reader.boolean ("enabled", t.m_enabled);
        reader.string ("sourceName", t.m_sourceName);
        return reader.finish();
    }

    juce::var toJson (const MBoxCrossTrackAnalysisConfiguration& c)
    {
        auto json = makeObject();
        set (json, "configurationId", (juce::int64) c.m_configurationId);
        set (json, "name", string (c.m_name));
        set (json, "sourceTapIds", toJsonArray (c.m_sourceTapIds));
        set (json, "algorithms", mapArray (c.m_algorithmConfigurations, [] (const auto& a) { return toJson (a); }));
        set (json, "enabled", c.m_enabled);
        return json;
    }

    juce::Result fromJson (const juce::var& json, MBoxCrossTrackAnalysisConfiguration& c)
    {
        Reader reader (json, "cross-track configuration");
        reader.integer ("configurationId", c.m_configurationId);
        reader.string ("name", c.m_name, true);
        reader.boolean ("enabled", c.m_enabled);

        if (const auto* ids = reader.array ("sourceTapIds", true))
        {
            c.m_sourceTapIds.clear();

            for (const auto& id : *ids)
                c.m_sourceTapIds.push_back ((std::int64_t) (juce::int64) id);
        }

        if (const auto* algorithms = reader.array ("algorithms"))
        {
            c.m_algorithmConfigurations.clear();

            for (const auto& item : *algorithms)
            {
                MBoxAnalysisAlgorithmConfiguration algorithm;
                reader.merge (fromJson (item, algorithm));
                c.m_algorithmConfigurations.push_back (std::move (algorithm));
            }
        }

        return reader.finish();
    }

    juce::var toJson (const MBoxAnalysisConfiguration& c)
    {
        auto json = makeObject();
        set (json, "configurationId", (juce::int64) c.m_configurationId);
        set (json, "playlist", string (c.m_playlistName));
        set (json, "song", string (c.m_songName));
        set (json, "name", string (c.m_name));
        set (json, "start", string (c.m_start));
        set (json, "end", string (c.m_end));
        set (json, "enabled", c.m_enabled);
        set (json, "aggregations", mapArray (c.m_aggregations, [] (const auto& a) { return toJson (a); }));
        set (json, "taps", mapArray (c.m_taps, [] (const auto& t) { return toJson (t); }));
        set (json, "crossTrack", mapArray (c.m_crossTrack, [] (const auto& x) { return toJson (x); }));
        set (json, "createdAt", string (c.m_createdAt));
        set (json, "updatedAt", string (c.m_updatedAt));
        return json;
    }

    juce::Result fromJson (const juce::var& json, MBoxAnalysisConfiguration& c)
    {
        Reader reader (json, "configuration");
        reader.integer ("configurationId", c.m_configurationId);
        reader.string ("playlist", c.m_playlistName);
        reader.string ("song", c.m_songName);
        reader.string ("name", c.m_name);
        reader.string ("start", c.m_start);
        reader.string ("end", c.m_end);
        reader.boolean ("enabled", c.m_enabled);
        reader.skip ("createdAt");
        reader.skip ("updatedAt");

        if (const auto* aggregations = reader.array ("aggregations"))
        {
            c.m_aggregations.clear();

            for (const auto& item : *aggregations)
            {
                MBoxAnalysisAggregationConfiguration aggregation;
                reader.merge (fromJson (item, aggregation));
                c.m_aggregations.push_back (aggregation);
            }
        }

        if (const auto* taps = reader.array ("taps"))
        {
            c.m_taps.clear();

            for (const auto& item : *taps)
            {
                MBoxAnalysisTapConfiguration tap;
                reader.merge (fromJson (item, tap));
                c.m_taps.push_back (tap);
            }
        }

        if (const auto* crossTrack = reader.array ("crossTrack"))
        {
            c.m_crossTrack.clear();

            for (const auto& item : *crossTrack)
            {
                MBoxCrossTrackAnalysisConfiguration x;
                reader.merge (fromJson (item, x));
                c.m_crossTrack.push_back (std::move (x));
            }
        }

        return reader.finish();
    }

    //==========================================================================
    // Results
    //==========================================================================
    juce::var toJson (const MBoxMeasurement& m)
    {
        auto json = makeObject();
        set (json, "type", toString (m.m_measurementType));
        set (json, "unit", toString (m.m_unit));
        set (json, "channelScope", toString (m.m_channelScope));
        set (json, "value", m.m_integerValue.has_value() ? number (m.m_integerValue) : number (m.m_value));
        set (json, "quality", toString (m.m_quality));
        set (json, "algorithmConfigurationId", (juce::int64) m.m_algorithmConfigurationId);
        set (json, "startSample", (juce::int64) m.m_measurementStartSample);
        set (json, "endSample", (juce::int64) m.m_measurementEndSample);
        return json;
    }

    juce::var toJson (const MBoxFrequencyBandMeasurement& b)
    {
        auto json = makeObject();
        set (json, "bandId", (juce::int64) b.m_bandId);
        set (json, "name", string (b.m_name));
        set (json, "minHz", b.m_minFrequency);
        set (json, "maxHz", b.m_maxFrequency);
        set (json, "linearEnergy", number (b.m_linearEnergy));
        set (json, "relativeEnergy", number (b.m_relativeEnergy));
        set (json, "levelDb", number (b.m_levelDb));
        set (json, "channelScope", toString (b.m_channelScope));
        set (json, "quality", toString (b.m_quality));
        set (json, "algorithmConfigurationId", (juce::int64) b.m_algorithmConfigurationId);
        return json;
    }

    juce::var toJson (const MBoxSpectrumMeasurement& s, bool withBins)
    {
        auto json = makeObject();
        set (json, "spectrumId", (juce::int64) s.m_spectrumId);
        set (json, "fftSize", s.m_fftSize);
        set (json, "binCount", (int) s.m_bins.size());
        set (json, "sampleRate", s.m_sampleRate);
        set (json, "frequencyResolution", s.m_frequencyResolution);
        set (json, "windowFunction", toString (s.m_windowFunction));
        set (json, "representation", toString (s.m_representation));
        set (json, "normalization", "amplitudeCorrected");
        set (json, "channelScope", toString (s.m_channelScope));
        set (json, "startSample", (juce::int64) s.m_measurementStartSample);
        set (json, "endSample", (juce::int64) s.m_measurementEndSample);
        set (json, "quality", toString (s.m_quality));
        set (json, "algorithmConfigurationId", (juce::int64) s.m_algorithmConfigurationId);

        if (withBins)
        {
            set (json, "encoding", "f32le-base64");
            set (json, "bins", binsToBase64 (s.m_bins));
        }

        return json;
    }

    juce::var toJson (const MBoxAnalysisFrame& f)
    {
        auto json = makeObject();
        set (json, "frameId", (juce::int64) f.m_frameId);
        set (json, "aggregationMode", toString (f.m_aggregationMode));
        set (json, "startSample", (juce::int64) f.m_startSample);
        set (json, "endSample", (juce::int64) f.m_endSample);
        set (json, "startTick", f.m_startTick);
        set (json, "endTick", f.m_endTick);

        if (f.m_bank > 0)
        {
            set (json, "bank", f.m_bank);
            set (json, "slot", f.m_slot);
        }

        set (json, "quality", toString (f.m_quality));
        set (json, "measurements", mapArray (f.m_measurements, [] (const auto& m) { return toJson (m); }));
        set (json, "frequencyBands", mapArray (f.m_frequencyBands, [] (const auto& b) { return toJson (b); }));
        set (json, "spectra", mapArray (f.m_spectra, [] (const auto& s) { return toJson (s, false); }));
        return json;
    }

    juce::var toJson (const MBoxAnalysisSummary& s)
    {
        auto json = makeObject();
        set (json, "frameId", (juce::int64) s.m_frameId);
        set (json, "startSample", (juce::int64) s.m_startSample);
        set (json, "endSample", (juce::int64) s.m_endSample);
        set (json, "startTick", (juce::int64) s.m_startTick);
        set (json, "endTick", (juce::int64) s.m_endTick);
        set (json, "capturedSamples", (juce::int64) s.m_capturedSampleCount);
        set (json, "processedSamples", (juce::int64) s.m_processedSampleCount);
        set (json, "droppedSamples", (juce::int64) s.m_droppedSampleCount);
        set (json, "measurements", mapArray (s.m_measurements, [] (const auto& m) { return toJson (m); }));
        set (json, "frequencyBands", mapArray (s.m_frequencyBands, [] (const auto& b) { return toJson (b); }));
        set (json, "spectra", mapArray (s.m_spectra, [] (const auto& x) { return toJson (x, false); }));
        return json;
    }

    juce::var toJson (const MBoxAnalysisResult& r)
    {
        auto json = makeObject();
        set (json, "resultId", (juce::int64) r.m_resultId);
        set (json, "sessionId", (juce::int64) r.m_sessionId);
        set (json, "tapId", (juce::int64) r.m_tapId);
        set (json, "sourceType", toString (r.m_sourceType));
        set (json, "trackId", r.m_trackId);
        set (json, "bus", r.m_bus);
        set (json, "sourceName", string (r.m_sourceName));
        set (json, "analysisPoint", toString (r.m_analysisPoint));
        set (json, "instrumentType", toString (r.m_instrumentType));
        set (json, "profileId", (juce::int64) r.m_profileId);
        set (json, "profileVersion", r.m_profileVersion);
        set (json, "channelCount", r.m_channelCount);
        set (json, "effectiveLatencySamples", (juce::int64) r.m_effectiveLatencySamples);
        set (json, "quality", toString (r.m_quality));
        set (json, "summary", toJson (r.m_summary));

        if (! r.m_frames.empty())
            set (json, "frames", mapArray (r.m_frames, [] (const auto& f) { return toJson (f); }));

        return json;
    }

    juce::var toJson (const MBoxCrossTrackAnalysisResult& r)
    {
        auto json = makeObject();
        set (json, "resultId", (juce::int64) r.m_resultId);
        set (json, "sessionId", (juce::int64) r.m_sessionId);
        set (json, "name", string (r.m_name));
        set (json, "sourceTapIds", toJsonArray (r.m_sourceTapIds));
        set (json, "quality", toString (r.m_quality));
        set (json, "summary", toJson (r.m_summary));

        if (! r.m_frames.empty())
            set (json, "frames", mapArray (r.m_frames, [] (const auto& f) { return toJson (f); }));

        return json;
    }

    juce::var toJson (const MBoxAnalysisSessionInfo& s)
    {
        auto json = makeObject();
        set (json, "sessionId", (juce::int64) s.m_sessionId);
        set (json, "playlist", string (s.m_playlistName));
        set (json, "song", string (s.m_songName));
        set (json, "configurationId", (juce::int64) s.m_configurationId);
        set (json, "state", toString (s.m_state));
        set (json, "quality", toString (s.m_quality));
        set (json, "startTick", (juce::int64) s.m_startTick);
        set (json, "endTick", (juce::int64) s.m_endTick);
        set (json, "startSample", (juce::int64) s.m_startSample);
        set (json, "endSample", (juce::int64) s.m_endSample);
        set (json, "sampleRate", s.m_sampleRate);
        set (json, "audioBlockSize", s.m_audioBlockSize);
        set (json, "audioGraphRevision", (juce::int64) s.m_audioGraphRevision);
        set (json, "engineVersion", string (s.m_engineVersion));
        set (json, "droppedBlocks", (juce::int64) s.m_droppedBlockCount);
        set (json, "droppedSamples", (juce::int64) s.m_droppedSampleCount);
        set (json, "createdAt", string (s.m_createdAt));
        set (json, "completedAt", s.m_completedAt.empty() ? juce::var() : string (s.m_completedAt));
        set (json, "error", string (s.m_errorMessage));
        return json;
    }

    juce::var toJson (const MBoxAnalysisProgress& p)
    {
        auto json = makeObject();
        set (json, "sessionId", (juce::int64) p.m_sessionId);
        set (json, "state", toString (p.m_state));
        set (json, "playbackProgress", number (p.m_playbackProgress));
        set (json, "processingProgress", number (p.m_processingProgress));
        set (json, "capturedSamples", (juce::int64) p.m_capturedSamples);
        set (json, "processedSamples", (juce::int64) p.m_processedSamples);
        set (json, "droppedSamples", (juce::int64) p.m_droppedSamples);
        set (json, "resultsAvailable", p.m_resultsAvailable);
        set (json, "error", string (p.m_errorMessage));
        return json;
    }

    //==========================================================================
    // Spectrum encoding
    //==========================================================================
    juce::MemoryBlock binsToBlob (const std::vector<float>& bins)
    {
        juce::MemoryBlock blob (bins.size() * 4);
        auto* bytes = static_cast<std::uint8_t*> (blob.getData());

        for (size_t i = 0; i < bins.size(); ++i)
        {
            std::uint32_t word;
            std::memcpy (&word, &bins[i], 4);

            for (int b = 0; b < 4; ++b)
                bytes[i * 4 + (size_t) b] = (std::uint8_t) (word >> (8 * b));
        }

        return blob;
    }

    std::vector<float> blobToBins (const juce::MemoryBlock& blob)
    {
        std::vector<float> bins (blob.getSize() / 4);
        const auto* bytes = static_cast<const std::uint8_t*> (blob.getData());

        for (size_t i = 0; i < bins.size(); ++i)
        {
            std::uint32_t word = 0;

            for (int b = 0; b < 4; ++b)
                word |= (std::uint32_t) bytes[i * 4 + (size_t) b] << (8 * b);

            std::memcpy (&bins[i], &word, 4);
        }

        return bins;
    }

    juce::String binsToBase64 (const std::vector<float>& bins)
    {
        const auto blob = binsToBlob (bins);
        return juce::Base64::toBase64 (blob.getData(), blob.getSize());
    }
}
