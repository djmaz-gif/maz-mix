#pragma once

#include <QByteArray>
#include <vector>

namespace mixxx {

/// Finds out where somebody is singing or rapping. A small convolutional neural
/// network that works with the spectrogram of BeatThis. See
/// tools/train_vocals.py for how it was made.
class VocalDetector {
  public:
    static constexpr int kBands = 128;
    /// Spectrogram frames per value of the result
    static constexpr int kFramesPerValue = 10;

    VocalDetector() = default;

    /// Returns false if the weights could not be loaded.
    bool load(const QByteArray& weights);
    bool isLoaded() const {
        return !m_inputScale.empty();
    }

    /// One frame of a log mel spectrogram, kBands values
    void addFrame(const float* pFrame);
    void finish();

    /// Only complete after finish(). Probabilities, 0..1
    const std::vector<float>& vocals() const {
        return m_vocals;
    }

  private:
    /// A row of weights for each input, the number of inputs is a multiple of 4.
    struct Layer {
        int in = 0;
        int out = 0;
        std::vector<float> weights;
        std::vector<float> bias;
    };

    static void multiply(const Layer& layer, const float* pIn, float* pOut);
    std::vector<float> run(int frames) const;
    void predict(int frames, int firstValue, int lastValue);

    std::vector<float> m_inputScale;
    std::vector<float> m_inputOffset;
    std::vector<Layer> m_convolutions;
    Layer m_hidden;
    Layer m_output;

    /// Starts with the frames that belong to the value m_firstValue
    std::vector<float> m_spectrum;
    int m_firstValue = 0;
    std::vector<float> m_vocals;
};

} // namespace mixxx
