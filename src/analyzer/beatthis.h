#pragma once

#include <QByteArray>
#include <QFuture>
#include <atomic>
#include <memory>
#include <vector>

#include "analyzer/vocaldetector.h"

namespace mixxx {

/// Finds the beats and the first beats of bars ("downbeats") of a track with
/// the small model of "Beat This!" by CPJKU, a neural network that has been
/// trained with music of many styles, including tracks with a live drummer.
///
/// https://github.com/CPJKU/beat_this (MIT license)
class BeatThis {
  public:
    static constexpr int kSampleRate = 22050;
    /// Predictions per second
    static constexpr int kFps = 50;

    BeatThis();
    ~BeatThis();

    /// Returns false if the weights could not be loaded.
    bool load(const QByteArray& weights);
    /// Optional, to find the vocals as well
    bool loadVocals(const QByteArray& weights) {
        return m_vocalDetector.load(weights);
    }

    /// Mono, kSampleRate
    void process(const float* pSamples, int count);
    void finish();

    /// Only available after finish().
    /// One logit per frame, a value above 0 means more likely than not.
    const std::vector<float>& beats() const {
        return m_beats;
    }
    const std::vector<float>& downbeats() const {
        return m_downbeats;
    }
    /// Probabilities, one per VocalDetector::kFramesPerValue frames. Empty
    /// without loadVocals().
    const std::vector<float>& vocals() const {
        return m_vocalDetector.vocals();
    }

  private:
    struct Network;

    void addSamples(const float* pSamples, int count);
    void addFrames();
    /// Runs the network in the background
    void predict(int start, int frames);
    void collectPredictions();

    struct Prediction {
        int start;
        int frames;
        QFuture<std::vector<float>> logits;
    };

    std::unique_ptr<Network> m_pNetwork;
    /// Samples not used up yet, extended by reflection at both ends
    std::vector<float> m_samples;
    bool m_started;
    /// Log mel spectrogram, starting with frame m_spectrumBegin
    std::vector<float> m_spectrum;
    int m_spectrumBegin;
    int m_frameCount;
    int m_nextChunk;
    std::vector<Prediction> m_predictions;
    VocalDetector m_vocalDetector;
    std::atomic<bool> m_canceled;
    std::vector<float> m_beats;
    std::vector<float> m_downbeats;
};

} // namespace mixxx
