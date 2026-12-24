#include "analyzer/plugins/analyzermazbeats.h"

#include <QFile>
#include <algorithm>
#include <array>
#include <cmath>
#include <numeric>

#include "analyzer/constants.h"
#include "util/assert.h"
#include "util/math.h"

namespace mixxx {

namespace {

const QString kWeightsPath = QStringLiteral(":/analyzer/beatthis-small.bin");

constexpr int kEnvelopeStep = 64;
/// Keeps the frequencies below about 100 Hz
constexpr double kBassSmoothing = 0.03;
/// Zero crossings of the resampling filter on each side
constexpr int kFilterCrossings = 16;

constexpr int kBeatsPerBar = 4;
constexpr int kMinBeats = 16;
/// Range of the tempos to show, slower and faster ones are doubled or halved
constexpr double kMinBpm = 78;
constexpr double kMaxBpm = 200;
/// A constant tempo must not deviate more than this from the beats
constexpr double kMaxDeviationSeconds = 0.012;
constexpr double kMinBeatSeconds = 0.15;
/// How many beats before and after a beat determine the tempo there
constexpr int kSmoothBeats = 8;
/// This many beats at about the same distance are a reliable tempo
constexpr int kSteadyBeats = 12;
constexpr double kSteadyTolerance = 0.07;
/// The kick proves the position of the beats if it is that much louder there
/// than between them, for this many beats, and if it isn't much quieter than
/// in the rest of the track
constexpr double kMinKickRatio = 1.5;
constexpr int kMinProvenBeats = 16;
constexpr double kMinKickLevel = 0.3;
/// The number of downbeats at an unexpected place that are needed to accept
/// that a bar was shorter or longer than 4 beats
constexpr double kBarChangePenalty = 6;

double median(std::vector<double> values) {
    DEBUG_ASSERT(!values.empty());
    const auto middle = values.begin() + values.size() / 2;
    std::nth_element(values.begin(), middle, values.end());
    if (values.size() % 2 == 1) {
        return *middle;
    }
    return (*middle + *std::max_element(values.begin(), middle)) / 2;
}

struct Line {
    double offset = 0;
    double slope = 0;

    double at(double x) const {
        return offset + slope * x;
    }
};

/// Weighted least squares
Line fitLine(const std::vector<double>& x,
        const std::vector<double>& y,
        const std::vector<double>& weights) {
    double sum = 0;
    double sumX = 0;
    double sumY = 0;
    for (size_t i = 0; i < x.size(); ++i) {
        sum += weights[i];
        sumX += weights[i] * x[i];
        sumY += weights[i] * y[i];
    }
    if (sum <= 0) {
        return {};
    }
    const double meanX = sumX / sum;
    const double meanY = sumY / sum;
    double covariance = 0;
    double variance = 0;
    for (size_t i = 0; i < x.size(); ++i) {
        covariance += weights[i] * (x[i] - meanX) * (y[i] - meanY);
        variance += weights[i] * (x[i] - meanX) * (x[i] - meanX);
    }
    Line line;
    line.slope = variance > 0 ? covariance / variance : 0;
    line.offset = meanY - line.slope * meanX;
    return line;
}

/// Positions of all local maxima above 0, in seconds
std::vector<double> findPeaks(const std::vector<float>& logits) {
    constexpr int kReach = 3;
    const int size = static_cast<int>(logits.size());
    std::vector<double> peaks;
    int previous = -2;
    int merged = 0;
    double position = 0;
    for (int i = 0; i < size; ++i) {
        if (logits[i] <= 0) {
            continue;
        }
        const auto begin = logits.begin() + std::max(0, i - kReach);
        const auto end = logits.begin() + std::min(size, i + kReach + 1);
        if (*std::max_element(begin, end) != logits[i]) {
            continue;
        }
        if (i == previous + 1) {
            // Two frames with the same value
            ++merged;
            position += (i - position) / merged;
            peaks.back() = position / BeatThis::kFps;
        } else {
            merged = 1;
            position = i;
            peaks.push_back(position / BeatThis::kFps);
        }
        previous = i;
    }
    return peaks;
}

/// Median distance of the peaks around peaks[i]
double lengthAround(const std::vector<double>& peaks, int i) {
    const int size = static_cast<int>(peaks.size());
    std::vector<double> lengths;
    for (int k = std::max(0, i - 9); k < std::min(size - 1, i + 8); ++k) {
        lengths.push_back(peaks[k + 1] - peaks[k]);
    }
    return median(lengths);
}

/// How much the lowest frequencies rise at a position, that is where a kick or
/// a bass note begins
double bassAttack(const std::vector<float>& bass, double envelopeStep, double position) {
    const auto index = [&](double seconds) {
        return std::clamp(static_cast<int>((position + seconds) / envelopeStep),
                0,
                static_cast<int>(bass.size()));
    };
    const int begin = index(-0.07);
    const int middle = index(-0.02);
    const int end = index(0.06);
    if (middle <= begin || end <= middle) {
        return 0;
    }
    const double before = std::accumulate(bass.begin() + begin, bass.begin() + middle, 0.0) /
            (middle - begin);
    const double highest = *std::max_element(bass.begin() + index(-0.03), bass.begin() + end);
    return std::max(0.0, highest - before);
}

/// In parts without drums the network may count the offbeats instead of the
/// beats. Moves the shorter parts by half a beat. Their downbeats are useless.
/// Parts where the kick proves that the network is right are not moved: some
/// tracks really continue half a beat earlier or later after a break. Returns
/// the positions of these breaks.
std::vector<double> moveOffbeats(std::vector<double>* pPeaks,
        std::vector<double>* pDownbeats,
        const std::vector<float>& bass,
        double envelopeStep) {
    std::vector<double>& peaks = *pPeaks;
    const int size = static_cast<int>(peaks.size());
    struct Part {
        int begin;
        int end;
        bool isOther;
        bool isProven;
        bool isMoved;
    };
    std::vector<Part> parts;
    std::vector<double> lengths(size);
    int others = 0;
    for (int i = 0; i < size; ++i) {
        lengths[i] = lengthAround(peaks, i);
        const double steps = i > 0 ? (peaks[i] - peaks[i - 1]) / lengths[i] : 0.5;
        if (std::abs(steps - std::floor(steps) - 0.5) < 0.2) {
            parts.push_back({i, i, !parts.empty() && !parts.back().isOther, false, false});
        }
        ++parts.back().end;
        others += parts.back().isOther ? 1 : 0;
    }

    std::vector<double> onBeat(size);
    for (int i = 0; i < size; ++i) {
        onBeat[i] = bassAttack(bass, envelopeStep, peaks[i]);
    }
    const double typical = median(onBeat);
    for (Part& part : parts) {
        const int count = part.end - part.begin;
        double on = 0;
        double off = 0;
        for (int i = part.begin; i < part.end; ++i) {
            on += onBeat[i];
            off += bassAttack(bass, envelopeStep, peaks[i] + lengths[i] / 2);
        }
        part.isProven = count >= kMinProvenBeats && on > 0 && on > kMinKickRatio * off &&
                on > kMinKickLevel * typical * count;
        part.isMoved = part.isOther == (others * 2 <= size) && !part.isProven;
    }

    const auto isUseless = [&](double downbeat) {
        const int next = std::min(size - 1,
                static_cast<int>(
                        std::lower_bound(peaks.begin(), peaks.end(), downbeat - 0.001) -
                        peaks.begin()));
        return std::any_of(parts.begin(), parts.end(), [next](const Part& part) {
            return part.isMoved && next >= part.begin && next < part.end;
        });
    };
    pDownbeats->erase(std::remove_if(pDownbeats->begin(), pDownbeats->end(), isUseless),
            pDownbeats->end());

    std::vector<double> breaks;
    std::vector<double> moved;
    int previousProven = -1;
    size_t keep = 0;
    for (int k = 0; k < static_cast<int>(parts.size()); ++k) {
        const Part& part = parts[k];
        if (part.isProven) {
            if (previousProven >= 0 && parts[previousProven].isOther != part.isOther) {
                // The few beats in between fit neither to one nor the other
                moved.resize(keep);
                breaks.push_back((moved.back() + peaks[part.begin]) / 2);
            }
            previousProven = k;
        }
        for (int i = part.begin; i < part.end; ++i) {
            moved.push_back(peaks[i] + (part.isMoved ? lengths[i] / 2 : 0));
        }
        if (part.isProven) {
            keep = moved.size();
        }
    }
    peaks = std::move(moved);
    std::sort(peaks.begin(), peaks.end());
    return breaks;
}

/// Numbers the beats, leaving out wrong ones and leaving gaps for missing ones
void numberBeats(const std::vector<double>& peaks,
        std::vector<double>* pNumbers,
        std::vector<double>* pBeats) {
    const int size = static_cast<int>(peaks.size());
    pNumbers->push_back(0);
    pBeats->push_back(peaks[0]);
    for (int i = 1; i < size; ++i) {
        const double steps = std::round(
                (peaks[i] - pBeats->back()) / lengthAround(peaks, i));
        if (steps >= 1) {
            pNumbers->push_back(pNumbers->back() + steps);
            pBeats->push_back(peaks[i]);
        }
    }
}

/// Without drums at the beginning or end of a track the network has to guess.
/// Returns the range of beats that begins and ends with a steady tempo.
std::pair<int, int> findSteadyRange(
        const std::vector<double>& numbers, const std::vector<double>& beats) {
    const int size = static_cast<int>(beats.size());
    const auto isSteady = [&](int begin) {
        std::vector<double> lengths;
        for (int i = begin; i < begin + kSteadyBeats; ++i) {
            lengths.push_back((beats[i + 1] - beats[i]) / (numbers[i + 1] - numbers[i]));
        }
        const double typical = median(lengths);
        return std::all_of(lengths.begin(), lengths.end(), [typical](double length) {
            return std::abs(length / typical - 1) < kSteadyTolerance;
        });
    };
    int begin = 0;
    while (begin + kSteadyBeats < size && !isSteady(begin)) {
        ++begin;
    }
    if (begin + kSteadyBeats >= size) {
        // Not steady at all
        return {0, size};
    }
    int end = size;
    while (!isSteady(end - 1 - kSteadyBeats)) {
        --end;
    }
    return {begin, end};
}

/// The network has a resolution of 20 ms. Positions become much more accurate
/// by fitting a line through the beats around each beat.
/// @param first, last the range of beats to use, without a break inside
double smoothBeat(const std::vector<double>& numbers,
        const std::vector<double>& beats,
        int number,
        int first,
        int last) {
    const auto index = [&](double value) {
        return static_cast<int>(std::lower_bound(numbers.begin() + first,
                                        numbers.begin() + last,
                                        value) -
                numbers.begin());
    };
    int begin = index(number - kSmoothBeats);
    int end = index(number + kSmoothBeats + 1);
    if (end - begin < 6) {
        // No drums here, use the closest known beats
        const int center = index(number);
        begin = std::max(first, center - 6);
        end = std::min(last, center + 6);
    }
    std::vector<double> x;
    double reach = 0;
    for (int i = begin; i < end; ++i) {
        x.push_back(numbers[i] - number);
        reach = std::max(reach, std::abs(x.back()));
    }
    const std::vector<double> y(beats.begin() + begin, beats.begin() + end);
    std::vector<double> weights;
    for (const double value : x) {
        weights.push_back(std::pow(
                std::max(1 - std::pow(std::abs(value) / (reach + 1), 3), 0.05), 3));
    }
    Line line;
    for (int pass = 0; pass < 3; ++pass) {
        line = fitLine(x, y, weights);
        std::vector<double> errors;
        for (size_t i = 0; i < x.size(); ++i) {
            errors.push_back(std::abs(y[i] - line.at(x[i])));
        }
        const double scale = 3 * std::max(median(errors), 0.004);
        for (size_t i = 0; i < x.size(); ++i) {
            const double error = errors[i] / scale;
            weights[i] /= 1 + error * error;
        }
    }
    return line.offset;
}

/// Corrects the constant delay of the network, by looking at how the loudness
/// rises around the beats.
double findOffset(const std::vector<double>& beats,
        const std::vector<float>& envelope,
        double envelopeStep) {
    const int size = static_cast<int>(envelope.size());
    if (size < 8) {
        return 0;
    }
    std::vector<double> rise(size, 0.0);
    for (int i = 2; i < size; ++i) {
        rise[i] = std::max(0.0f,
                std::min(envelope[i], envelope[i - 1]) -
                        std::min(envelope[i - 1], envelope[i - 2]));
    }
    std::vector<double> onsets(size, 0.0);
    for (int i = 0; i < size; ++i) {
        onsets[i] = 0.5 * rise[i] + 0.25 * (i > 0 ? rise[i - 1] : 0) +
                0.25 * (i + 1 < size ? rise[i + 1] : 0);
    }

    constexpr int kSteps = 35;
    std::vector<double> means;
    for (int step = -kSteps; step <= kSteps; ++step) {
        double sum = 0;
        for (const double beat : beats) {
            const double position = std::clamp(
                    (beat + step * 0.001) / envelopeStep, 0.0, size - 1.001);
            const int index = static_cast<int>(position);
            const double fraction = position - index;
            sum += onsets[index] * (1 - fraction) + onsets[index + 1] * fraction;
        }
        means.push_back(sum / beats.size());
    }
    const int peak = static_cast<int>(
            std::max_element(means.begin(), means.end()) - means.begin());
    const double middle = median(means);
    if (peak == 0 || peak == 2 * kSteps || means[peak] < 1.5 * middle) {
        return 0;
    }
    // Take the center of the peak. Drums, bass and keys don't start at exactly
    // the same time, the highest value may belong to any of them.
    const double threshold = (means[peak] + middle) / 2;
    int begin = peak;
    int end = peak;
    while (begin > 0 && means[begin - 1] > threshold) {
        --begin;
    }
    while (end < 2 * kSteps && means[end + 1] > threshold) {
        ++end;
    }
    double sum = 0;
    double total = 0;
    for (int i = begin; i <= end; ++i) {
        sum += (i - kSteps) * 0.001 * (means[i] - threshold);
        total += means[i] - threshold;
    }
    return total > 0 ? sum / total : 0;
}

/// Position in the bar (0..3) of each beat. Bars have 4 beats, except where a
/// lot of downbeats tell that there was a shorter or longer one.
std::vector<int> countBars(const std::vector<double>& beats,
        const std::vector<double>& downbeats) {
    const int size = static_cast<int>(beats.size());
    std::vector<bool> isDownbeat(size, false);
    for (const double downbeat : downbeats) {
        const auto next = std::lower_bound(beats.begin(), beats.end(), downbeat);
        int index = std::min(static_cast<int>(next - beats.begin()), size - 1);
        if (index > 0 && downbeat - beats[index - 1] < beats[index] - downbeat) {
            --index;
        }
        isDownbeat[index] = true;
    }

    // Viterbi algorithm
    std::array<double, kBeatsPerBar> scores = {};
    std::vector<std::array<int, kBeatsPerBar>> origins(size);
    for (int i = 0; i < size; ++i) {
        const int best = static_cast<int>(
                std::max_element(scores.begin(), scores.end()) - scores.begin());
        std::array<double, kBeatsPerBar> newScores;
        for (int position = 0; position < kBeatsPerBar; ++position) {
            const int previous = (position + kBeatsPerBar - 1) % kBeatsPerBar;
            const bool change = scores[previous] < scores[best] - kBarChangePenalty;
            origins[i][position] = change ? best : previous;
            newScores[position] =
                    change ? scores[best] - kBarChangePenalty : scores[previous];
            if (isDownbeat[i]) {
                newScores[position] += position == 0 ? 1 : -1;
            }
        }
        scores = newScores;
    }
    std::vector<int> positions(size);
    int position = static_cast<int>(
            std::max_element(scores.begin(), scores.end()) - scores.begin());
    for (int i = size - 1; i >= 0; --i) {
        positions[i] = position;
        position = origins[i][position];
    }
    return positions;
}

} // namespace

TrackedBeats trackBeats(const std::vector<float>& beatLogits,
        const std::vector<float>& downbeatLogits,
        const std::vector<float>& envelope,
        const std::vector<float>& bass,
        double envelopeStep) {
    std::vector<double> peaks = findPeaks(beatLogits);
    if (static_cast<int>(peaks.size()) < kMinBeats) {
        return {};
    }
    std::vector<double> downbeatPeaks = findPeaks(downbeatLogits);
    const std::vector<double> breaks =
            moveOffbeats(&peaks, &downbeatPeaks, bass, envelopeStep);
    if (static_cast<int>(peaks.size()) < kMinBeats) {
        return {};
    }
    std::vector<double> numbers;
    std::vector<double> known;
    numberBeats(peaks, &numbers, &known);
    const auto [steadyBegin, steadyEnd] = findSteadyRange(numbers, known);
    numbers = std::vector<double>(numbers.begin() + steadyBegin, numbers.begin() + steadyEnd);
    known = std::vector<double>(known.begin() + steadyBegin, known.begin() + steadyEnd);
    if (static_cast<int>(known.size()) < kMinBeats) {
        return {};
    }
    const double firstNumber = numbers.front();
    for (double& number : numbers) {
        number -= firstNumber;
    }
    const int count = static_cast<int>(numbers.back()) + 1;

    // Does a constant tempo fit for the whole track?
    std::vector<double> weights(known.size(), 1.0);
    Line line;
    size_t fitting = 0;
    for (int pass = 0; pass < 4; ++pass) {
        line = fitLine(numbers, known, weights);
        fitting = 0;
        for (size_t i = 0; i < known.size(); ++i) {
            const bool fits = std::abs(known[i] - line.at(numbers[i])) < 0.05;
            weights[i] = fits ? 1.0 : 0.0;
            fitting += fits ? 1 : 0;
        }
        if (fitting * 5 < known.size() * 4) {
            break;
        }
    }
    std::vector<double> beats(count);
    std::vector<double> deviations(count);
    int first = 0;
    for (size_t part = 0; part <= breaks.size(); ++part) {
        const int last = part == breaks.size()
                ? static_cast<int>(known.size())
                : static_cast<int>(
                          std::lower_bound(known.begin(), known.end(), breaks[part]) -
                          known.begin());
        const bool isLast = part == breaks.size();
        if (!isLast && (last - first < kMinBeats || static_cast<int>(known.size()) - last < kMinBeats)) {
            // The other side of the break has been cut off
            continue;
        }
        const int begin = static_cast<int>(numbers[first]);
        const int end = static_cast<int>(numbers[last - 1]);
        for (int i = begin; i <= end; ++i) {
            beats[i] = smoothBeat(numbers, known, i, first, last);
        }
        if (first > 0) {
            // Spread the beats of the break evenly
            const int before = static_cast<int>(numbers[first - 1]);
            for (int i = before + 1; i < begin; ++i) {
                beats[i] = beats[before] +
                        (beats[begin] - beats[before]) * (i - before) / (begin - before);
            }
        }
        first = last;
    }
    for (int i = 0; i < count; ++i) {
        deviations[i] = std::abs(beats[i] - line.at(i));
    }
    const auto percentile = deviations.begin() + (count - 1) * 95 / 100;
    std::nth_element(deviations.begin(), percentile, deviations.end());

    TrackedBeats result;
    result.constantTempo = fitting * 5 >= known.size() * 4 &&
            *percentile < kMaxDeviationSeconds;
    if (result.constantTempo) {
        for (int i = 0; i < count; ++i) {
            beats[i] = line.at(i);
        }
    }
    for (int i = 1; i < count; ++i) {
        if (beats[i] - beats[i - 1] < kMinBeatSeconds) {
            // Impossible for music
            return {};
        }
    }
    const double offset = findOffset(beats, envelope, envelopeStep);
    for (double& beat : beats) {
        beat += offset;
    }

    // Downbeats outside of the range of beats don't count
    std::vector<double> downbeats;
    for (const double downbeat : downbeatPeaks) {
        if (downbeat > beats.front() - kMinBeatSeconds &&
                downbeat < beats.back() + kMinBeatSeconds) {
            downbeats.push_back(downbeat);
        }
    }
    std::vector<int> positions = countBars(beats, downbeats);

    const double bpm = 60.0 * (count - 1) / (beats.back() - beats.front());
    if (bpm < kMinBpm) {
        std::vector<double> moreBeats;
        std::vector<int> morePositions;
        for (int i = 0; i < count; ++i) {
            moreBeats.push_back(beats[i]);
            morePositions.push_back(2 * positions[i] % kBeatsPerBar);
            if (i + 1 < count) {
                moreBeats.push_back((beats[i] + beats[i + 1]) / 2);
                morePositions.push_back((2 * positions[i] + 1) % kBeatsPerBar);
            }
        }
        beats = std::move(moreBeats);
        positions = std::move(morePositions);
    } else if (bpm > kMaxBpm) {
        std::vector<double> lessBeats;
        std::vector<int> lessPositions;
        int bar = 0;
        for (int i = 0; i < count; ++i) {
            if (positions[i] == 0) {
                ++bar;
            }
            if (positions[i] % 2 == 0) {
                lessBeats.push_back(beats[i]);
                lessPositions.push_back(positions[i] / 2 + (bar % 2) * 2);
            }
        }
        beats = std::move(lessBeats);
        positions = std::move(lessPositions);
    }

    // Count back from the first steady beats to the beginning of the track
    if (static_cast<int>(beats.size()) > kMinBeats) {
        const double length = (beats[kMinBeats] - beats[0]) / kMinBeats;
        std::vector<double> earlier;
        while (beats.front() - (earlier.size() + 1) * length >= 0) {
            earlier.push_back(beats.front() - (earlier.size() + 1) * length);
        }
        const int added = static_cast<int>(earlier.size());
        const int first = positions.front() + kBeatsPerBar * added - added;
        std::vector<int> earlierPositions;
        for (int i = 0; i < added; ++i) {
            earlierPositions.push_back((first + i) % kBeatsPerBar);
        }
        beats.insert(beats.begin(), earlier.rbegin(), earlier.rend());
        positions.insert(positions.begin(), earlierPositions.begin(), earlierPositions.end());
    }

    for (int i = 0; i < static_cast<int>(beats.size()); ++i) {
        if (positions[i] == 0) {
            result.bars.push_back(i);
        }
    }
    result.beats = std::move(beats);
    return result;
}

bool AnalyzerMazBeats::initialize(mixxx::audio::SampleRate sampleRate) {
    if (!sampleRate.isValid()) {
        return false;
    }
    QFile weights(kWeightsPath);
    if (!weights.open(QIODevice::ReadOnly) || !m_network.load(weights.readAll())) {
        qWarning() << "AnalyzerMazBeats: could not load" << kWeightsPath;
        return false;
    }
    m_sampleRate = sampleRate;

    const int rate = static_cast<int>(sampleRate.value());
    const int divisor = std::gcd(rate, BeatThis::kSampleRate);
    m_up = BeatThis::kSampleRate / divisor;
    m_down = rate / divisor;
    // Windowed sinc, a bit below the Nyquist frequency of the lower rate
    const double cutoff = 0.92 * std::min(1.0, static_cast<double>(m_up) / m_down);
    const int reach = static_cast<int>(std::ceil(kFilterCrossings / cutoff));
    m_taps = 2 * reach;
    m_filter.resize(static_cast<size_t>(m_up) * m_taps);
    for (int phase = 0; phase < m_up; ++phase) {
        double sum = 0;
        for (int tap = 0; tap < m_taps; ++tap) {
            const double x = tap - (reach - 1) - static_cast<double>(phase) / m_up;
            const double angle = M_PI * x * cutoff;
            const double sinc = std::abs(angle) < 1e-9 ? 1.0 : std::sin(angle) / angle;
            const double window = std::abs(x) >= reach
                    ? 0.0
                    : 0.42 + 0.5 * std::cos(M_PI * x / reach) +
                            0.08 * std::cos(2 * M_PI * x / reach);
            const double value = sinc * window;
            m_filter[static_cast<size_t>(phase) * m_taps + tap] = static_cast<float>(value);
            sum += value;
        }
        for (int tap = 0; tap < m_taps; ++tap) {
            m_filter[static_cast<size_t>(phase) * m_taps + tap] /= static_cast<float>(sum);
        }
    }
    m_input.assign(reach - 1, 0.0f);
    m_inputPosition = 0;
    return true;
}

bool AnalyzerMazBeats::processSamples(const CSAMPLE* pIn, SINT iLen) {
    DEBUG_ASSERT(iLen % kAnalysisChannels == 0);
    for (SINT i = 0; i < iLen; i += kAnalysisChannels) {
        m_input.push_back((pIn[i] + pIn[i + 1]) * 0.5f);
    }
    resample();
    return true;
}

void AnalyzerMazBeats::resample() {
    std::vector<float> output;
    while (true) {
        const auto index = static_cast<size_t>(m_inputPosition / m_up);
        if (index + m_taps > m_input.size()) {
            break;
        }
        const float* pFilter = &m_filter[static_cast<size_t>(m_inputPosition % m_up) * m_taps];
        const float* pInput = &m_input[index];
        float sum = 0;
        for (int tap = 0; tap < m_taps; ++tap) {
            sum += pFilter[tap] * pInput[tap];
        }
        output.push_back(sum);
        m_inputPosition += m_down;
    }
    const qint64 used = std::min(m_inputPosition / m_up, static_cast<qint64>(m_input.size()));
    m_input.erase(m_input.begin(), m_input.begin() + used);
    m_inputPosition -= used * m_up;

    addEnvelope(output);
    m_network.process(output.data(), static_cast<int>(output.size()));
}

void AnalyzerMazBeats::addEnvelope(const std::vector<float>& samples) {
    for (const float sample : samples) {
        m_envelopeSum += static_cast<double>(sample) * sample;
        m_bassLow1 += kBassSmoothing * (sample - m_bassLow1);
        m_bassLow2 += kBassSmoothing * (m_bassLow1 - m_bassLow2);
        m_bassSum += m_bassLow2 * m_bassLow2;
        if (++m_envelopeCount == kEnvelopeStep) {
            m_envelope.push_back(static_cast<float>(
                    std::log(m_envelopeSum / kEnvelopeStep + 1e-5)));
            m_bass.push_back(static_cast<float>(std::sqrt(m_bassSum / kEnvelopeStep)));
            m_bassSum = 0;
            m_envelopeSum = 0;
            m_envelopeCount = 0;
        }
    }
}

bool AnalyzerMazBeats::finalize() {
    m_input.insert(m_input.end(), m_taps, 0.0f);
    resample();
    m_network.finish();
    TrackedBeats result = trackBeats(m_network.beats(),
            m_network.downbeats(),
            m_envelope,
            m_bass,
            static_cast<double>(kEnvelopeStep) / BeatThis::kSampleRate);
    m_beats = std::move(result.beats);
    m_bars = std::move(result.bars);
    m_constantTempo = result.constantTempo;
    return !m_beats.empty();
}

QVector<mixxx::audio::FramePos> AnalyzerMazBeats::getBeats() const {
    QVector<mixxx::audio::FramePos> beats;
    beats.reserve(static_cast<int>(m_beats.size()));
    for (const double beat : m_beats) {
        beats.append(mixxx::audio::FramePos(beat * m_sampleRate));
    }
    return beats;
}

mixxx::BeatsPointer AnalyzerMazBeats::makeBeats(const QString& subVersion) const {
    const auto frame = [this](int beat) {
        return mixxx::audio::FramePos(m_beats[beat] * m_sampleRate).toNearestFrameBoundary();
    };
    const int lastBeat = static_cast<int>(m_beats.size()) - 1;
    if (m_bars.empty() || lastBeat < kMinBeats) {
        return nullptr;
    }

    bool regular = true;
    for (size_t i = 1; i < m_bars.size(); ++i) {
        regular = regular && m_bars[i] - m_bars[i - 1] == kBeatsPerBar;
    }
    if (m_constantTempo && regular) {
        return Beats::fromConstTempo(m_sampleRate,
                frame(m_bars.front()),
                mixxx::Bpm(60.0 * lastBeat / (m_beats.back() - m_beats.front())),
                subVersion);
    }

    // A marker for each bar. Beats before the first one get the tempo of its bar.
    std::vector<BeatMarker> markers;
    for (size_t i = 1; i < m_bars.size(); ++i) {
        markers.push_back(BeatMarker(frame(m_bars[i - 1]), m_bars[i] - m_bars[i - 1]));
    }
    const int tempoBegin = lastBeat - 2 * kBeatsPerBar;
    return Beats::fromBeatMarkers(m_sampleRate,
            markers,
            frame(m_bars.back()),
            mixxx::Bpm(60.0 * (lastBeat - tempoBegin) /
                    (m_beats.back() - m_beats[tempoBegin])),
            subVersion);
}

} // namespace mixxx
