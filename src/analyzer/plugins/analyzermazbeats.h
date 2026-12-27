#pragma once

#include <QObject>
#include <vector>

#include "analyzer/beatthis.h"
#include "analyzer/plugins/analyzerplugin.h"
#include "util/types.h"

namespace mixxx {

/// Beats and bars, found by a neural network. In contrast to the other
/// analyzers the result follows the tempo of a live drummer and knows the
/// first beat of each bar.
class AnalyzerMazBeats : public AnalyzerBeatsPlugin {
  public:
    static AnalyzerPluginInfo pluginInfo() {
        return AnalyzerPluginInfo(
                "mazbeats",
                "CPJKU, MaZ",
                QObject::tr("Beat This! (AI, follows live drummers and counts bars)"),
                true);
    }

    AnalyzerMazBeats() = default;
    ~AnalyzerMazBeats() override = default;

    AnalyzerPluginInfo info() const override {
        return pluginInfo();
    }

    bool initialize(mixxx::audio::SampleRate sampleRate) override;
    bool processSamples(const CSAMPLE* pIn, SINT iLen) override;
    bool finalize() override;

    bool supportsBeatTracking() const override {
        return true;
    }

    QVector<mixxx::audio::FramePos> getBeats() const override;

    mixxx::BeatsPointer makeBeats(const QString& subVersion) const override;

    mixxx::VocalsPointer getVocals() const override;

  private:
    void resample();
    void addEnvelope(const std::vector<float>& samples);

    BeatThis m_network;
    mixxx::audio::SampleRate m_sampleRate;

    // Conversion to BeatThis::kSampleRate = m_sampleRate * m_up / m_down
    int m_up = 1;
    int m_down = 1;
    int m_taps = 0;
    /// m_taps coefficients for each of the m_up phases
    std::vector<float> m_filter;
    std::vector<float> m_input;
    /// Position of the next output sample in m_input, in 1 / m_up samples
    qint64 m_inputPosition = 0;

    /// Log energy, one value per kEnvelopeStep samples
    std::vector<float> m_envelope;
    double m_envelopeSum = 0;
    int m_envelopeCount = 0;
    /// Level of the kick and the bass, one value per kEnvelopeStep samples
    std::vector<float> m_bass;
    double m_bassSum = 0;
    /// State of the low-pass filter
    double m_bassLow1 = 0;
    double m_bassLow2 = 0;

    /// Seconds
    std::vector<double> m_beats;
    /// Indexes of the first beats of all bars in m_beats
    std::vector<int> m_bars;
    bool m_constantTempo = false;
};

/// The beats and bars of a track, given the raw predictions of the network and
/// the loudness of the track. Separated from the class above for tests.
struct TrackedBeats {
    std::vector<double> beats;
    std::vector<int> bars;
    bool constantTempo = false;
};

/// @param beatLogits, downbeatLogits BeatThis::kFps values per second
/// @param envelope log energies
/// @param bass level of the lowest frequencies, may be empty
/// @param envelopeStep seconds per value of envelope and bass
TrackedBeats trackBeats(const std::vector<float>& beatLogits,
        const std::vector<float>& downbeatLogits,
        const std::vector<float>& envelope,
        const std::vector<float>& bass,
        double envelopeStep);

} // namespace mixxx
