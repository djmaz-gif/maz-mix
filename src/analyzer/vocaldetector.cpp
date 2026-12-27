#include "analyzer/vocaldetector.h"

#include <QtEndian>
#include <algorithm>
#include <array>
#include <cmath>

#include "util/assert.h"

#if defined(_MSC_VER)
#define RESTRICT __restrict
#else
#define RESTRICT __restrict__
#endif

namespace mixxx {

namespace {

/// Each convolution is followed by a pooling of bands and frames
struct Stage {
    int channels;
    int bands;
    int frames;
};
constexpr std::array<Stage, 4> kStages = {{
        {16, 2, 1},
        {24, 2, 5},
        {32, 2, 2},
        {48, 4, 1},
}};
constexpr int kLastBands = 4;
constexpr int kHiddenSize = 48;
/// Frames or values seen by the convolutions
constexpr int kKernelSize = 3;
constexpr int kLastKernelSize = 5;

/// 30 seconds at once, the values close to the edges are not used
constexpr int kChunkValues = 150;
constexpr int kBorderValues = 8;

int roundUpTo4(int value) {
    return (value + 3) / 4 * 4;
}

} // namespace

bool VocalDetector::load(const QByteArray& weights) {
    if (!weights.startsWith("VOC1") || weights.size() % 4 != 0) {
        return false;
    }
    qsizetype pos = 4;
    const auto read = [&](int size) {
        std::vector<float> values(size);
        for (float& value : values) {
            if (pos < weights.size()) {
                value = qFromLittleEndian<float>(weights.constData() + pos);
            }
            pos += 4;
        }
        return values;
    };
    const auto readLayer = [&](int in, int out) {
        Layer layer;
        layer.in = roundUpTo4(in);
        layer.out = out;
        layer.weights = read(in * out);
        layer.weights.resize(static_cast<size_t>(layer.in) * out);
        layer.bias = read(out);
        return layer;
    };
    std::vector<float> scale = read(kBands);
    m_inputOffset = read(kBands);
    m_convolutions.clear();
    int channels = 1;
    for (const Stage& stage : kStages) {
        m_convolutions.push_back(
                readLayer(kKernelSize * kKernelSize * channels, stage.channels));
        channels = stage.channels;
    }
    m_hidden = readLayer(kLastKernelSize * kLastBands * channels, kHiddenSize);
    m_output = readLayer(kLastKernelSize * kHiddenSize, 1);
    if (pos != weights.size()) {
        return false;
    }
    m_inputScale = std::move(scale);
    return true;
}

// static
void VocalDetector::multiply(const Layer& layer, const float* pIn, float* RESTRICT pOut) {
    const int out = layer.out;
    std::copy_n(layer.bias.data(), out, pOut);
    for (int i = 0; i < layer.in; i += 4) {
        const float* RESTRICT pW = layer.weights.data() + static_cast<size_t>(i) * out;
        const float x0 = pIn[i];
        const float x1 = pIn[i + 1];
        const float x2 = pIn[i + 2];
        const float x3 = pIn[i + 3];
        for (int j = 0; j < out; ++j) {
            pOut[j] += x0 * pW[j] + x1 * pW[out + j] +
                    x2 * pW[2 * out + j] + x3 * pW[3 * out + j];
        }
    }
}

std::vector<float> VocalDetector::run(int frames) const {
    // Ordered (frame, band, channel)
    std::vector<float> x(static_cast<size_t>(frames) * kBands);
    for (size_t i = 0; i < x.size(); ++i) {
        x[i] = m_spectrum[i] * m_inputScale[i % kBands] + m_inputOffset[i % kBands];
    }
    int bands = kBands;
    int channels = 1;
    for (size_t s = 0; s < kStages.size(); ++s) {
        const Stage& stage = kStages[s];
        const Layer& layer = m_convolutions[s];
        const int outFrames = frames / stage.frames;
        const int outBands = bands / stage.bands;
        // This also is the rectifier
        std::vector<float> y(static_cast<size_t>(outFrames) * outBands * stage.channels, 0.0f);
        std::vector<float> patch(layer.in);
        std::array<float, 64> result;
        DEBUG_ASSERT(stage.channels <= static_cast<int>(result.size()));
        for (int frame = 0; frame < outFrames * stage.frames; ++frame) {
            for (int band = 0; band < bands; ++band) {
                // One source band after the other, frames within
                float* pPatch = patch.data();
                for (int sourceBand = band - 1; sourceBand <= band + 1; ++sourceBand) {
                    for (int source = frame - 1; source <= frame + 1; ++source) {
                        if (sourceBand < 0 || sourceBand >= bands || source < 0 ||
                                source >= frames) {
                            std::fill_n(pPatch, channels, 0.0f);
                        } else {
                            std::copy_n(&x[(static_cast<size_t>(source) * bands + sourceBand) *
                                                channels],
                                    channels,
                                    pPatch);
                        }
                        pPatch += channels;
                    }
                }
                multiply(layer, patch.data(), result.data());
                float* RESTRICT pY = &y[(static_cast<size_t>(frame / stage.frames) * outBands +
                                                band / stage.bands) *
                        stage.channels];
                for (int i = 0; i < stage.channels; ++i) {
                    pY[i] = std::max(pY[i], result[i]);
                }
            }
        }
        x = std::move(y);
        frames = outFrames;
        bands = outBands;
        channels = stage.channels;
    }
    const auto convolve = [frames](const Layer& layer, const std::vector<float>& input, int size) {
        std::vector<float> output(static_cast<size_t>(frames) * layer.out);
        std::vector<float> patch(layer.in);
        for (int frame = 0; frame < frames; ++frame) {
            for (int i = 0; i < kLastKernelSize; ++i) {
                const int source = frame + i - kLastKernelSize / 2;
                if (source < 0 || source >= frames) {
                    std::fill_n(&patch[static_cast<size_t>(i) * size], size, 0.0f);
                } else {
                    std::copy_n(&input[static_cast<size_t>(source) * size],
                            size,
                            &patch[static_cast<size_t>(i) * size]);
                }
            }
            multiply(layer, patch.data(), &output[static_cast<size_t>(frame) * layer.out]);
        }
        return output;
    };
    std::vector<float> hidden = convolve(m_hidden, x, bands * channels);
    for (float& value : hidden) {
        value = std::max(value, 0.0f);
    }
    std::vector<float> logits = convolve(m_output, hidden, kHiddenSize);
    for (float& value : logits) {
        value = 1.0f / (1.0f + std::exp(-value));
    }
    return logits;
}

void VocalDetector::addFrame(const float* pFrame) {
    m_spectrum.insert(m_spectrum.end(), pFrame, pFrame + kBands);
    constexpr int kChunkFrames = kChunkValues * kFramesPerValue;
    if (m_spectrum.size() < static_cast<size_t>(kChunkFrames) * kBands) {
        return;
    }
    predict(kChunkFrames, m_firstValue, m_firstValue + kChunkValues - kBorderValues);
    constexpr int kStep = kChunkValues - 2 * kBorderValues;
    m_spectrum.erase(m_spectrum.begin(),
            m_spectrum.begin() + static_cast<ptrdiff_t>(kStep) * kFramesPerValue * kBands);
    m_firstValue += kStep;
}

void VocalDetector::finish() {
    const int values = static_cast<int>(m_spectrum.size()) / kBands / kFramesPerValue;
    if (values > 0) {
        predict(values * kFramesPerValue, m_firstValue, m_firstValue + values);
    }
    m_spectrum.clear();
}

void VocalDetector::predict(int frames, int firstValue, int lastValue) {
    const std::vector<float> values = run(frames);
    for (int i = static_cast<int>(m_vocals.size()); i < lastValue; ++i) {
        m_vocals.push_back(values[i - firstValue]);
    }
}

} // namespace mixxx
