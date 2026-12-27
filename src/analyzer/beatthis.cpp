#include "analyzer/beatthis.h"

#include <dsp/transforms/FFT.h>

#include <QCoreApplication>
#include <QThread>
#include <QThreadPool>
#include <QtConcurrentRun>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

#include "util/assert.h"
#include "util/math.h"

#if defined(_MSC_VER)
#define RESTRICT __restrict
#else
#define RESTRICT __restrict__
#endif

namespace mixxx {

namespace {

constexpr int kFftSize = 1024;
constexpr int kHop = BeatThis::kSampleRate / BeatThis::kFps;
constexpr int kBins = kFftSize / 2 + 1;
constexpr int kMels = 128;
constexpr double kMelMinHz = 30.0;
constexpr double kMelMaxHz = 11000.0;
constexpr float kLogMultiplier = 1000.0f;

constexpr int kChunkFrames = 1500;
/// Predictions at the edges of a chunk are not reliable
constexpr int kBorderFrames = 6;
constexpr int kChunkStep = kChunkFrames - 2 * kBorderFrames;

constexpr int kHeadDim = 32;
constexpr int kStemDim = 32;
constexpr int kStemBands = kMels / 4;
constexpr int kDim = 128;
constexpr int kLayers = 6;

using Vector = std::vector<float>;

/// A row of weights per input
struct Matrix {
    int in = 0;
    int out = 0;
    Vector weights;
    Vector bias;
};

struct Attention {
    Vector gamma;
    Matrix qkv;
    Matrix gates;
    Matrix out;
};

struct FeedForward {
    Vector gamma;
    Matrix expand;
    Matrix reduce;
};

struct FrontendBlock {
    Attention attentionF;
    FeedForward feedForwardF;
    Attention attentionT;
    FeedForward feedForwardT;
    Matrix convolution;
};

struct Layer {
    Attention attention;
    FeedForward feedForward;
};

/// Written such that compilers can vectorize loops around it, for x <= 0
inline float fastExp(float x) {
    // The limit is far from denormal numbers, they are very slow on x86
    x = std::max(x, -50.0f) * 1.44269504f;
    const int i = static_cast<int>(x);
    const float f = (x - static_cast<float>(i)) * 0.693147181f;
    // -0.6931 < f <= 0
    const float p = 1.0f +
            f * (1.0f + f * (0.5f + f * (1.66666667e-1f + f * (4.16666667e-2f + f * (8.33333333e-3f + f * 1.38888889e-3f)))));
    const int bits = (i + 127) << 23;
    float scale;
    std::memcpy(&scale, &bits, sizeof(scale));
    return p * scale;
}

/// x * normal cumulative distribution, Abramowitz and Stegun 7.1.26
inline float gelu(float x) {
    const float z = std::fabs(x) * 0.707106781f;
    const float t = 1.0f / (1.0f + 0.3275911f * z);
    const float tail = 0.5f * t *
            (0.254829592f + t * (-0.284496736f + t * (1.421413741f + t * (-1.453152027f + t * 1.061405429f)))) *
            fastExp(-z * z);
    return x > 0 ? x - x * tail : x * tail;
}

void applyGelu(float* RESTRICT pValues, int count) {
    for (int i = 0; i < count; ++i) {
        pValues[i] = gelu(pValues[i]);
    }
}

/// pOut[i] = matrix * pIn[i] for each of the rows
void multiply(const Matrix& matrix, const float* pIn, float* pOut, int rows) {
    const int in = matrix.in;
    const int out = matrix.out;
    for (int row = 0; row < rows; ++row) {
        const float* pX = pIn + static_cast<size_t>(row) * in;
        float* RESTRICT pY = pOut + static_cast<size_t>(row) * out;
        if (matrix.bias.empty()) {
            std::fill_n(pY, out, 0.0f);
        } else {
            std::copy_n(matrix.bias.data(), out, pY);
        }
        // All matrices have a multiple of 4 inputs
        for (int i = 0; i < in; i += 4) {
            const float* RESTRICT pW = matrix.weights.data() + static_cast<size_t>(i) * out;
            const float x0 = pX[i];
            const float x1 = pX[i + 1];
            const float x2 = pX[i + 2];
            const float x3 = pX[i + 3];
            for (int j = 0; j < out; ++j) {
                pY[j] += x0 * pW[j] + x1 * pW[out + j] +
                        x2 * pW[2 * out + j] + x3 * pW[3 * out + j];
            }
        }
    }
}

void normalize(const Vector& gamma, const float* pIn, float* RESTRICT pOut, int rows) {
    const int dim = static_cast<int>(gamma.size());
    for (int row = 0; row < rows; ++row) {
        const float* pX = pIn + static_cast<size_t>(row) * dim;
        float sum = 0;
        for (int i = 0; i < dim; ++i) {
            sum += pX[i] * pX[i];
        }
        const float scale = std::sqrt(static_cast<float>(dim) / std::max(sum, 1e-24f));
        for (int i = 0; i < dim; ++i) {
            pOut[static_cast<size_t>(row) * dim + i] = pX[i] * scale * gamma[i];
        }
    }
}

/// Rotary position embedding: cosine and sine for each position and frequency
struct Rotary {
    explicit Rotary(int length)
            : cosine(static_cast<size_t>(length) * kHeadDim / 2),
              sine(cosine.size()) {
        for (int n = 0; n < length; ++n) {
            for (int i = 0; i < kHeadDim / 2; ++i) {
                const double angle = n * std::pow(10000.0, -2.0 * i / kHeadDim);
                cosine[static_cast<size_t>(n) * kHeadDim / 2 + i] =
                        static_cast<float>(std::cos(angle));
                sine[static_cast<size_t>(n) * kHeadDim / 2 + i] =
                        static_cast<float>(std::sin(angle));
            }
        }
    }
    Vector cosine;
    Vector sine;
};

/// Adds the result to the rows of pX
void attend(const Attention& attention, const Rotary& rotary, float* pX, int rows) {
    const int dim = static_cast<int>(attention.gamma.size());
    const int heads = dim / kHeadDim;
    const size_t values = static_cast<size_t>(rows) * dim;

    Vector x(values);
    normalize(attention.gamma, pX, x.data(), rows);
    Vector qkv(values * 3);
    multiply(attention.qkv, x.data(), qkv.data(), rows);
    Vector gates(static_cast<size_t>(rows) * heads);
    multiply(attention.gates, x.data(), gates.data(), rows);

    // Keys and values have one line per dimension here, so that the loops
    // below run over all positions.
    Vector keys(static_cast<size_t>(rows) * kHeadDim);
    Vector vals(static_cast<size_t>(rows) * kHeadDim);
    Vector weights(rows);
    Vector result(values);
    const float scale = 1.0f / std::sqrt(static_cast<float>(kHeadDim));

    for (int head = 0; head < heads; ++head) {
        const auto rotated = [&](int row, int part, float* pOut) {
            const float* pIn = &qkv[static_cast<size_t>(row) * dim * 3 +
                    part * dim + head * kHeadDim];
            const float* pCos = &rotary.cosine[static_cast<size_t>(row) * kHeadDim / 2];
            const float* pSin = &rotary.sine[static_cast<size_t>(row) * kHeadDim / 2];
            for (int i = 0; i < kHeadDim / 2; ++i) {
                pOut[2 * i] = pIn[2 * i] * pCos[i] - pIn[2 * i + 1] * pSin[i];
                pOut[2 * i + 1] = pIn[2 * i + 1] * pCos[i] + pIn[2 * i] * pSin[i];
            }
        };
        for (int row = 0; row < rows; ++row) {
            std::array<float, kHeadDim> key;
            rotated(row, 1, key.data());
            const float* pValue = &qkv[static_cast<size_t>(row) * dim * 3 +
                    2 * dim + head * kHeadDim];
            for (int i = 0; i < kHeadDim; ++i) {
                keys[static_cast<size_t>(i) * rows + row] = key[i];
                vals[static_cast<size_t>(i) * rows + row] = pValue[i];
            }
        }
        for (int row = 0; row < rows; ++row) {
            std::array<float, kHeadDim> query;
            rotated(row, 0, query.data());
            float* RESTRICT pWeights = weights.data();
            std::fill_n(pWeights, rows, 0.0f);
            for (int i = 0; i < kHeadDim; i += 4) {
                const float* RESTRICT pK = keys.data() + static_cast<size_t>(i) * rows;
                const float q0 = query[i] * scale;
                const float q1 = query[i + 1] * scale;
                const float q2 = query[i + 2] * scale;
                const float q3 = query[i + 3] * scale;
                for (int j = 0; j < rows; ++j) {
                    pWeights[j] += q0 * pK[j] + q1 * pK[rows + j] +
                            q2 * pK[2 * rows + j] + q3 * pK[3 * rows + j];
                }
            }
            float highest = pWeights[0];
            for (int j = 0; j < rows; ++j) {
                highest = std::max(highest, pWeights[j]);
            }
            float sum = 0;
            for (int j = 0; j < rows; ++j) {
                pWeights[j] = fastExp(pWeights[j] - highest);
                sum += pWeights[j];
            }
            const float gate = 1.0f /
                    (1.0f + std::exp(-gates[static_cast<size_t>(row) * heads + head]));
            const float factor = gate / sum;
            float* pResult = &result[static_cast<size_t>(row) * dim + head * kHeadDim];
            for (int i = 0; i < kHeadDim; i += 4) {
                const float* RESTRICT pV = vals.data() + static_cast<size_t>(i) * rows;
                float r0 = 0;
                float r1 = 0;
                float r2 = 0;
                float r3 = 0;
                for (int j = 0; j < rows; ++j) {
                    r0 += pWeights[j] * pV[j];
                    r1 += pWeights[j] * pV[rows + j];
                    r2 += pWeights[j] * pV[2 * rows + j];
                    r3 += pWeights[j] * pV[3 * rows + j];
                }
                pResult[i] = r0 * factor;
                pResult[i + 1] = r1 * factor;
                pResult[i + 2] = r2 * factor;
                pResult[i + 3] = r3 * factor;
            }
        }
    }

    multiply(attention.out, result.data(), x.data(), rows);
    for (size_t i = 0; i < values; ++i) {
        pX[i] += x[i];
    }
}

/// Adds the result to the rows of pX
void feedForward(const FeedForward& layer, float* pX, int rows) {
    // In small portions, which stay in the cache
    constexpr int kRows = 32;
    const int dim = static_cast<int>(layer.gamma.size());
    Vector x(static_cast<size_t>(kRows) * dim);
    Vector inner(static_cast<size_t>(kRows) * layer.expand.out);
    for (int begin = 0; begin < rows; begin += kRows) {
        const int count = std::min(kRows, rows - begin);
        float* pPart = pX + static_cast<size_t>(begin) * dim;
        normalize(layer.gamma, pPart, x.data(), count);
        multiply(layer.expand, x.data(), inner.data(), count);
        applyGelu(inner.data(), count * layer.expand.out);
        multiply(layer.reduce, inner.data(), x.data(), count);
        for (int i = 0; i < count * dim; ++i) {
            pPart[i] += x[i];
        }
    }
}

/// Input and output are ordered (band, frame, channel). Joins groups of bands,
/// 3 frames wide.
Vector convolve(const Matrix& matrix, const Vector& input, int bands, int frames, int channels) {
    const int group = matrix.in / (3 * channels);
    const int outBands = bands / group;
    Vector output(static_cast<size_t>(outBands) * frames * matrix.out);
    Vector patch(matrix.in);
    for (int band = 0; band < outBands; ++band) {
        for (int frame = 0; frame < frames; ++frame) {
            float* pPatch = patch.data();
            for (int g = 0; g < group; ++g) {
                for (int offset = -1; offset <= 1; ++offset) {
                    const int source = frame + offset;
                    if (source < 0 || source >= frames) {
                        std::fill_n(pPatch, channels, 0.0f);
                    } else {
                        std::copy_n(&input[(static_cast<size_t>(band * group + g) *
                                                           frames +
                                                   source) *
                                            channels],
                                channels,
                                pPatch);
                    }
                    pPatch += channels;
                }
            }
            multiply(matrix,
                    patch.data(),
                    &output[(static_cast<size_t>(band) * frames + frame) * matrix.out],
                    1);
        }
    }
    applyGelu(output.data(), static_cast<int>(output.size()));
    return output;
}

float halfToFloat(quint16 half) {
    const int exponent = (half >> 10) & 0x1f;
    const int mantissa = half & 0x3ff;
    const float value = exponent == 0
            ? std::ldexp(static_cast<float>(mantissa), -24)
            : std::ldexp(static_cast<float>(mantissa + 1024), exponent - 25);
    return (half & 0x8000) ? -value : value;
}

class Reader {
  public:
    explicit Reader(const QByteArray& data)
            : m_data(data),
              m_pos(4) {
    }

    Vector vector(int size) {
        Vector result(size);
        if (m_pos + 2 * static_cast<qsizetype>(size) > m_data.size()) {
            m_failed = true;
            return result;
        }
        for (float& value : result) {
            const auto low = static_cast<quint8>(m_data[m_pos]);
            const auto high = static_cast<quint8>(m_data[m_pos + 1]);
            value = halfToFloat(static_cast<quint16>(low | (high << 8)));
            m_pos += 2;
        }
        return result;
    }

    Matrix matrix(int in, int out, bool bias) {
        Matrix result;
        result.in = in;
        result.out = out;
        result.weights = vector(in * out);
        if (bias) {
            result.bias = vector(out);
        }
        return result;
    }

    Attention attention(int dim) {
        Attention result;
        result.gamma = vector(dim);
        result.qkv = matrix(dim, 3 * dim, false);
        result.gates = matrix(dim, dim / kHeadDim, true);
        result.out = matrix(dim, dim, false);
        return result;
    }

    FeedForward feedForward(int dim) {
        FeedForward result;
        result.gamma = vector(dim);
        result.expand = matrix(dim, 4 * dim, true);
        result.reduce = matrix(4 * dim, dim, true);
        return result;
    }

    bool complete() const {
        return !m_failed && m_pos == m_data.size();
    }

  private:
    const QByteArray& m_data;
    qsizetype m_pos;
    bool m_failed = false;
};

double hzToMel(double hz) {
    return hz < 1000.0 ? hz * 3.0 / 200.0 : 15.0 + std::log(hz / 1000.0) * 27.0 / std::log(6.4);
}

double melToHz(double mel) {
    return mel < 15.0 ? mel * 200.0 / 3.0 : 1000.0 * std::exp((mel - 15.0) * std::log(6.4) / 27.0);
}

/// Shared by all analyzers. Leaves some cores alone for the audio engine and
/// the user interface.
QThreadPool* threadPool() {
    static QThreadPool* const s_pPool = [] {
        auto* const pPool = new QThreadPool(QCoreApplication::instance());
        pPool->setMaxThreadCount(std::max(1, QThread::idealThreadCount() - 2));
        pPool->setThreadPriority(QThread::LowPriority);
        return pPool;
    }();
    return s_pPool;
}

} // namespace

struct BeatThis::Network {
    Network()
            : fft(kFftSize),
              window(kFftSize),
              melWeights(static_cast<size_t>(kMels) * kBins),
              rotary(kChunkFrames) {
        for (int i = 0; i < kFftSize; ++i) {
            window[i] = 0.5 - 0.5 * std::cos(2.0 * M_PI * i / kFftSize);
        }
        std::array<double, kMels + 2> edges;
        const double melMin = hzToMel(kMelMinHz);
        const double melMax = hzToMel(kMelMaxHz);
        for (int i = 0; i < kMels + 2; ++i) {
            edges[i] = melToHz(melMin + (melMax - melMin) * i / (kMels + 1));
        }
        for (int mel = 0; mel < kMels; ++mel) {
            for (int bin = 0; bin < kBins; ++bin) {
                const double hz = static_cast<double>(bin) * kSampleRate / kFftSize;
                const double up = (hz - edges[mel]) / (edges[mel + 1] - edges[mel]);
                const double down = (edges[mel + 2] - hz) / (edges[mel + 2] - edges[mel + 1]);
                melWeights[static_cast<size_t>(mel) * kBins + bin] =
                        static_cast<float>(std::max(0.0, std::min(up, down)));
            }
        }
    }

    /// kFftSize samples to kMels values
    void spectrum(const float* pSamples, float* pOut) {
        std::array<double, kFftSize> input;
        std::array<double, kFftSize> magnitudes;
        for (int i = 0; i < kFftSize; ++i) {
            input[i] = pSamples[i] * window[i];
        }
        fft.forwardMagnitude(input.data(), magnitudes.data());
        std::array<float, kBins> bins;
        for (int i = 0; i < kBins; ++i) {
            bins[i] = static_cast<float>(magnitudes[i] / std::sqrt(kFftSize));
        }
        for (int mel = 0; mel < kMels; ++mel) {
            const float* pWeights = &melWeights[static_cast<size_t>(mel) * kBins];
            float sum = 0;
            for (int i = 0; i < kBins; ++i) {
                sum += pWeights[i] * bins[i];
            }
            pOut[mel] = std::log1p(kLogMultiplier * sum);
        }
    }

    /// Returns the logits of beat and downbeat for each frame
    Vector run(const Vector& spectrum, int frames) const {
        // (band, frame, channel)
        Vector x(spectrum.size());
        for (int frame = 0; frame < frames; ++frame) {
            for (int mel = 0; mel < kMels; ++mel) {
                x[static_cast<size_t>(mel) * frames + frame] =
                        spectrum[static_cast<size_t>(frame) * kMels + mel] * inputScale[mel] +
                        inputOffset[mel];
            }
        }
        x = convolve(stem, x, kMels, frames, 1);
        int bands = kStemBands;
        int channels = kStemDim;
        for (const FrontendBlock& block : blocks) {
            Vector column(static_cast<size_t>(bands) * channels);
            for (int frame = 0; frame < frames; ++frame) {
                for (int band = 0; band < bands; ++band) {
                    std::copy_n(&x[(static_cast<size_t>(band) * frames + frame) * channels],
                            channels,
                            &column[static_cast<size_t>(band) * channels]);
                }
                attend(block.attentionF, rotary, column.data(), bands);
                feedForward(block.feedForwardF, column.data(), bands);
                for (int band = 0; band < bands; ++band) {
                    std::copy_n(&column[static_cast<size_t>(band) * channels],
                            channels,
                            &x[(static_cast<size_t>(band) * frames + frame) * channels]);
                }
            }
            for (int band = 0; band < bands; ++band) {
                float* pBand = &x[static_cast<size_t>(band) * frames * channels];
                attend(block.attentionT, rotary, pBand, frames);
                feedForward(block.feedForwardT, pBand, frames);
            }
            x = convolve(block.convolution, x, bands, frames, channels);
            bands /= 2;
            channels *= 2;
        }

        Vector joined(static_cast<size_t>(frames) * bands * channels);
        for (int frame = 0; frame < frames; ++frame) {
            for (int band = 0; band < bands; ++band) {
                std::copy_n(&x[(static_cast<size_t>(band) * frames + frame) * channels],
                        channels,
                        &joined[(static_cast<size_t>(frame) * bands + band) * channels]);
            }
        }
        Vector y(static_cast<size_t>(frames) * kDim);
        multiply(linear, joined.data(), y.data(), frames);
        for (const Layer& layer : layers) {
            attend(layer.attention, rotary, y.data(), frames);
            feedForward(layer.feedForward, y.data(), frames);
        }
        Vector normalized(y.size());
        normalize(gamma, y.data(), normalized.data(), frames);
        Vector logits(static_cast<size_t>(frames) * 2);
        multiply(head, normalized.data(), logits.data(), frames);
        for (int frame = 0; frame < frames; ++frame) {
            // The first output only stands for beats that are not downbeats
            logits[2 * frame] += logits[2 * frame + 1];
        }
        return logits;
    }

    FFTReal fft;
    std::vector<double> window;
    Vector melWeights;
    Rotary rotary;

    Vector inputScale;
    Vector inputOffset;
    Matrix stem;
    std::array<FrontendBlock, 3> blocks;
    Matrix linear;
    std::array<Layer, kLayers> layers;
    Vector gamma;
    Matrix head;
};

BeatThis::BeatThis()
        : m_started(false),
          m_spectrumBegin(0),
          m_frameCount(0),
          m_nextChunk(-kBorderFrames),
          m_canceled(false) {
}

BeatThis::~BeatThis() {
    m_canceled = true;
    for (Prediction& prediction : m_predictions) {
        prediction.logits.waitForFinished();
    }
}

bool BeatThis::load(const QByteArray& weights) {
    if (!weights.startsWith("BTH1")) {
        return false;
    }
    auto pNetwork = std::make_unique<Network>();
    Reader reader(weights);
    pNetwork->inputScale = reader.vector(kMels);
    pNetwork->inputOffset = reader.vector(kMels);
    pNetwork->stem = reader.matrix(4 * 3, kStemDim, true);
    int channels = kStemDim;
    int bands = kStemBands;
    for (FrontendBlock& block : pNetwork->blocks) {
        block.attentionF = reader.attention(channels);
        block.feedForwardF = reader.feedForward(channels);
        block.attentionT = reader.attention(channels);
        block.feedForwardT = reader.feedForward(channels);
        block.convolution = reader.matrix(2 * 3 * channels, 2 * channels, true);
        channels *= 2;
        bands /= 2;
    }
    pNetwork->linear = reader.matrix(bands * channels, kDim, true);
    for (Layer& layer : pNetwork->layers) {
        layer.attention = reader.attention(kDim);
        layer.feedForward = reader.feedForward(kDim);
    }
    pNetwork->gamma = reader.vector(kDim);
    pNetwork->head = reader.matrix(kDim, 2, true);
    if (!reader.complete()) {
        return false;
    }
    m_pNetwork = std::move(pNetwork);
    return true;
}

void BeatThis::process(const float* pSamples, int count) {
    VERIFY_OR_DEBUG_ASSERT(m_pNetwork) {
        return;
    }
    if (m_started) {
        addSamples(pSamples, count);
        return;
    }
    // The first frame is centered on the first sample, mirror the samples after it
    m_samples.insert(m_samples.end(), pSamples, pSamples + count);
    if (m_samples.size() <= kFftSize / 2) {
        return;
    }
    Vector samples(m_samples.rend() - (kFftSize / 2 + 1), m_samples.rend() - 1);
    samples.insert(samples.end(), m_samples.begin(), m_samples.end());
    m_samples.clear();
    m_started = true;
    addSamples(samples.data(), static_cast<int>(samples.size()));
}

void BeatThis::addSamples(const float* pSamples, int count) {
    m_samples.insert(m_samples.end(), pSamples, pSamples + count);
    addFrames();
    while (m_frameCount >= m_nextChunk + kChunkFrames) {
        predict(m_nextChunk, kChunkFrames);
        m_nextChunk += kChunkStep;
        // Keep a full chunk, the last one may begin before the next one
        const int unused = m_frameCount - kChunkFrames - m_spectrumBegin;
        if (unused > 0) {
            m_spectrum.erase(m_spectrum.begin(),
                    m_spectrum.begin() + static_cast<ptrdiff_t>(unused) * kMels);
            m_spectrumBegin += unused;
        }
    }
}

void BeatThis::addFrames() {
    size_t begin = 0;
    std::array<float, kMels> frame;
    while (m_samples.size() >= begin + kFftSize) {
        m_pNetwork->spectrum(&m_samples[begin], frame.data());
        m_spectrum.insert(m_spectrum.end(), frame.begin(), frame.end());
        if (m_vocalDetector.isLoaded()) {
            m_vocalDetector.addFrame(frame.data());
        }
        ++m_frameCount;
        begin += kHop;
    }
    m_samples.erase(m_samples.begin(), m_samples.begin() + std::min(begin, m_samples.size()));
}

void BeatThis::finish() {
    if (!m_pNetwork || !m_started) {
        return;
    }
    // Mirror the samples before the last one
    if (m_samples.size() > kFftSize / 2) {
        const Vector mirrored(m_samples.rbegin() + 1, m_samples.rbegin() + 1 + kFftSize / 2);
        m_samples.insert(m_samples.end(), mirrored.begin(), mirrored.end());
        addFrames();
    }
    if (m_nextChunk + kBorderFrames < m_frameCount) {
        const int start = m_nextChunk < 0
                ? m_nextChunk
                : m_frameCount - (kChunkFrames - kBorderFrames);
        predict(start, std::min(kChunkFrames, m_frameCount + kBorderFrames - start));
    }
    collectPredictions();
    m_vocalDetector.finish();
    m_spectrum.clear();
    m_samples.clear();
}

void BeatThis::predict(int start, int frames) {
    // Frames outside of the track are 0
    Vector chunk(static_cast<size_t>(frames) * kMels);
    const int first = std::max(start, m_spectrumBegin);
    const int last = std::min(start + frames, m_frameCount);
    DEBUG_ASSERT(start < 0 || start >= m_spectrumBegin);
    if (first < last) {
        std::copy(m_spectrum.begin() + static_cast<ptrdiff_t>(first - m_spectrumBegin) * kMels,
                m_spectrum.begin() + static_cast<ptrdiff_t>(last - m_spectrumBegin) * kMels,
                chunk.begin() + static_cast<ptrdiff_t>(first - start) * kMels);
    }
    m_predictions.push_back({start,
            frames,
            QtConcurrent::run(threadPool(),
                    [this, frames, chunk = std::move(chunk)]() -> Vector {
                        return m_canceled ? Vector() : m_pNetwork->run(chunk, frames);
                    })});
}

void BeatThis::collectPredictions() {
    for (Prediction& prediction : m_predictions) {
        const Vector logits = prediction.logits.result();
        const int start = prediction.start;
        const int end = std::min(start + prediction.frames - kBorderFrames, m_frameCount);
        for (int frame = static_cast<int>(m_beats.size()); frame < end; ++frame) {
            m_beats.push_back(logits[2 * static_cast<size_t>(frame - start)]);
            m_downbeats.push_back(logits[2 * static_cast<size_t>(frame - start) + 1]);
        }
    }
    m_predictions.clear();
}

} // namespace mixxx
