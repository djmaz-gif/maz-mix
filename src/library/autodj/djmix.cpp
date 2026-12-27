#include "library/autodj/djmix.h"

#include <QDir>
#include <QFileInfo>
#include <QRegularExpression>
#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

#include "track/keyutils.h"
#include "track/track.h"
#include "util/math.h"
#include "waveform/waveform.h"

namespace djmix {

namespace {

using mixxx::audio::FramePos;
using mixxx::track::io::key::ChromaticKey;

constexpr int kBeatsPerBar = 4;
constexpr int kBarsPerPhrase = 4;
constexpr int kBeatsPerPhrase = kBeatsPerBar * kBarsPerPhrase;
constexpr int kMinMixBeats = 8;
constexpr int kMaxMixBeats = 64;
constexpr int kMaxManualMixBeats = 16;
constexpr int kMaxTailBeats = 16;
constexpr int kCutBeats = 4;
/// Length of a mix if the keys clash
constexpr int kMaxClashingBeats = 32;
constexpr int kMaxClashingTailBeats = 8;
/// At most this much of a beginning without drums is mixed
constexpr int kMaxIntroBeats = 32;
/// Shorter ones are left out, the track starts with its first kick then
constexpr int kMinIntroBeats = 8;

/// Drums weaker than this, compared to the typical bar, are only a fill, a
/// hi-hat or somebody clapping.
constexpr double kMinDrums = 0.6;
/// A hit between the beats that would be heard as a wrong beat
constexpr double kMaxOffbeatHit = 0.8;

/// The longest break at the beginning of a track that is recognized
constexpr int kMaxBreakBars = 32;
/// How much louder the track must get after a break, if the bass comes in and
/// if it was already there. Many verses are a bit quieter than the chorus.
constexpr double kMinDropDecibels = 3.0;
constexpr double kMinDropDecibelsWithBass = 5.0;
constexpr double kMinBassDropDecibels = 4.0;
/// Everything below this counts as silence
constexpr double kMinDecibels = -24.0;
/// A track is fading out when it gets this much quieter than usual
constexpr double kFadedDecibels = -5.0;
/// How many bars at the end of a track determine where its phrases start
constexpr int kPhraseSearchBars = 48;

/// Club tracks begin and end with drums, made for mixing them. That much of
/// the beginning is played over the previous track, without its bass.
constexpr int kMaxClubLeadBeats = 128;
constexpr int kMaxClubTailBeats = 32;
constexpr int kTailBars = kMaxClubTailBeats / kBeatsPerBar;
/// The same if the outgoing track is not a club track
constexpr int kMaxMixedLeadBeats = 64;
/// Length of the intro if nothing special happens at its end
constexpr int kDefaultIntroBars = 16;
constexpr int kMinIntroBars = 8;
constexpr int kMaxIntroBars = 48;
constexpr int kMaxOutroBars = 48;
constexpr double kMinClubBpm = 108;
/// Computers don't get faster or slower
constexpr double kSteadyBarTolerance = 0.002;
constexpr double kMinSteadyBars = 0.95;
/// Average strength of the drums that is needed for dancing
constexpr double kMinIntroDrums = 0.6;
/// All instruments are playing in a part of a track that is louder than this
constexpr double kFullMidDecibels = -1.8;
constexpr double kFullLowDecibels = -1.5;
/// Everything is playing from the first bar on, don't wait too long then
constexpr double kFullIntroDecibels = -1.0;
/// There is no kick and no bass
constexpr double kQuietLowDecibels = -6.0;
constexpr double kMinIntroStepDecibels = 2.5;
constexpr double kMinIntroBassStepDecibels = 4.0;
constexpr double kMinOutroStepDecibels = 2.0;

/// Singing or rapping, compared to the probability
constexpr double kMinVocals = 0.5;
/// A singer takes a breath, this is no end of a line
constexpr int kMaxBreathBeats = 1;
/// How much earlier a track may be left to not interrupt a singer
constexpr int kMaxBeatsForVocals = 64;
/// Length of the handover of the melody
constexpr double kHandoverBeats = 4.0;

/// The bass of a bar is missing if it is that much quieter than usual, in dB
constexpr double kNormalBassVariation = 4.0;
constexpr double kMaxMissingBass = 10.0;

constexpr double kDefaultFadeSeconds = 8.0;
constexpr double kMinFadeSeconds = 0.2;
/// Keeps it short when the beats of both tracks don't match
constexpr double kMaxUnmatchedFadeSeconds = 2.0;

constexpr int kStemDrums = 0;
constexpr int kStemBass = 1;
constexpr int kStemMelody = 2;
constexpr int kStemVocals = 3;
constexpr int kStemCount = 4;

/// Rises from 0 to 1 while progress moves from begin to end.
double ramp(double progress, double begin, double end) {
    return std::clamp((progress - begin) / (end - begin), 0.0, 1.0);
}

/// Counts the beats of a track from a beat known (or assumed) to be the first
/// beat of a bar and phrase.
class BeatCounter {
  public:
    BeatCounter(const mixxx::Beats& beats, FramePos origin)
            : m_beats(beats),
              m_origin(closest(origin)) {
    }

    FramePos position(int beat) const {
        auto it = m_origin;
        it += beat;
        return *it;
    }

    int closestBeat(FramePos position) const {
        return closest(position) - m_origin;
    }

    /// The first beat at or after the position
    int nextBeat(FramePos position) const {
        return m_beats.iteratorFrom(position) - m_origin;
    }

    int previousBeat(FramePos position) const {
        const auto it = m_beats.iteratorFrom(position);
        const int beat = it - m_origin;
        return *it > position ? beat - 1 : beat;
    }

    double halfBeatFrames(int beat) const {
        return (position(beat + 1) - position(beat)) / 2;
    }

    mixxx::Bpm bpmAt(int beat, mixxx::audio::SampleRate sampleRate) const {
        const double beatFrames = position(beat + kBeatsPerBar) - position(beat);
        if (beatFrames <= 0) {
            return {};
        }
        return mixxx::Bpm(60.0 * kBeatsPerBar * sampleRate / beatFrames);
    }

  private:
    mixxx::Beats::ConstIterator closest(FramePos position) const {
        const auto next = m_beats.iteratorFrom(position);
        const auto previous = std::prev(next);
        return (*next - position) <= (position - *previous) ? next : previous;
    }

    const mixxx::Beats& m_beats;
    const mixxx::Beats::ConstIterator m_origin;
};

/// On which beats somebody is singing. Short gaps are filled.
class SungBeats {
  public:
    SungBeats(const TrackInfo& track, const BeatCounter& beats) {
        if (!track.hasVocals) {
            return;
        }
        for (const Bar& bar : track.bars) {
            const int first = beats.closestBeat(bar.position);
            for (int i = 0; i < kBeatsPerBar; ++i) {
                const int beat = first + i;
                if (beat < 0) {
                    continue;
                }
                if (beat >= static_cast<int>(m_beats.size())) {
                    m_beats.resize(beat + 1);
                }
                m_beats[beat] = bar.vocals[i] >= kMinVocals;
            }
        }
        int last = -1;
        for (int beat = 0; beat < static_cast<int>(m_beats.size()); ++beat) {
            if (!m_beats[beat]) {
                continue;
            }
            if (last >= 0 && beat - last - 1 <= kMaxBreathBeats) {
                std::fill(m_beats.begin() + last, m_beats.begin() + beat, true);
            }
            last = beat;
        }
    }

    bool isKnown() const {
        return !m_beats.empty();
    }

    bool operator[](int beat) const {
        return beat >= 0 && beat < static_cast<int>(m_beats.size()) && m_beats[beat];
    }

    int count(int begin, int end) const {
        int sum = 0;
        for (int beat = begin; beat < end; ++beat) {
            sum += (*this)[beat] ? 1 : 0;
        }
        return sum;
    }

    /// The first beat without vocals, at or after begin
    std::optional<int> lineEnd(int begin, int end) const {
        for (int beat = begin; beat <= end; ++beat) {
            if (!(*this)[beat]) {
                return beat;
            }
        }
        return std::nullopt;
    }

  private:
    std::vector<bool> m_beats;
};

double decibels(double energy) {
    return 10 * std::log10(energy + 1e-10);
}

double averageBass(const std::array<double, kBeatsPerBar>& bass) {
    double energy = 0;
    for (const double level : bass) {
        energy += std::pow(10, level / 10) / kBeatsPerBar;
    }
    return decibels(energy);
}

/// How much of its bass a track lacks in the bars before and after a beat
class MissingBass {
  public:
    MissingBass(const TrackInfo& track, const BeatCounter& beats, int origin)
            : m_origin(origin) {
        for (const Bar& bar : track.bars) {
            const int first = beats.closestBeat(bar.position);
            for (int i = 0; i < kBeatsPerBar; ++i) {
                const int beat = first + i;
                if (beat < 0) {
                    continue;
                }
                if (beat >= static_cast<int>(m_levels.size())) {
                    m_levels.resize(beat + 1, kMinDecibels);
                }
                m_levels[beat] = bar.bass[i];
            }
        }
    }

    /// 0 if the bass is there, otherwise dB, not more than kMaxMissingBass
    double operator()(int beat) const {
        std::array<double, kBeatsPerBar> levels;
        for (int i = 0; i < kBeatsPerBar; ++i) {
            const int index = m_origin + beat + i;
            levels[i] = index >= 0 && index < static_cast<int>(m_levels.size())
                    ? m_levels[index]
                    : kMinDecibels;
        }
        return std::clamp(-averageBass(levels) - kNormalBassVariation, 0.0, kMaxMissingBass);
    }

  private:
    const int m_origin;
    std::vector<double> m_levels;
};

/// Finds the bar where the bass of the incoming track replaces the other one, so
/// that there is always one of them. This is the swap whenever possible.
///
/// @param latest the last beat after the swap where it is possible
int findBassSwap(const Plan& plan,
        int lead,
        int latest,
        const MissingBass& fromBass,
        const MissingBass& toBass) {
    // The bass has to go with the melody of the same track
    constexpr double kLeftBehindCost = 2;
    constexpr double kDistanceCost = 1;
    constexpr double kMinImprovement = 6;
    // The intro of a club track has to stay below the old track
    const int earliest = plan.isClubIntro ? 0 : -std::min(lead - kBeatsPerBar, kBeatsPerPhrase);
    const auto cost = [&](int bassSwap) {
        double sum = kDistanceCost * std::abs(bassSwap) / kBeatsPerBar;
        for (int beat = std::min(earliest, 0); beat <= latest; beat += kBeatsPerBar) {
            sum += beat < bassSwap ? fromBass(beat) : toBass(beat);
        }
        if (plan.handoverEnd < 0) {
            sum += kLeftBehindCost *
                    std::max(0.0, std::min(bassSwap, 0) - plan.handoverEnd);
        }
        return sum;
    };
    int best = 0;
    double bestCost = cost(0) - kMinImprovement;
    for (int beat = earliest; beat <= latest; beat += kBeatsPerBar) {
        // There has to be a bass that takes over
        if (beat != 0 && toBass(beat) <= kMaxMissingBass / 4 && cost(beat) <= bestCost) {
            best = beat;
            bestCost = cost(beat);
        }
    }
    return best;
}

double seconds(const TrackInfo& track, double frames) {
    return frames / track.sampleRate / track.rateRatio;
}

double frames(const TrackInfo& track, double seconds) {
    return seconds * track.sampleRate * track.rateRatio;
}

Plan makeFade(const TrackInfo& from,
        const TrackInfo& to,
        double transitionSeconds,
        bool now,
        bool keepToPosition) {
    double fadeSeconds = transitionSeconds > 0 ? transitionSeconds : kDefaultFadeSeconds;
    const double toStart = (keepToPosition ? to.position : to.start).value();
    fadeSeconds = std::min(fadeSeconds, seconds(to, to.trackEnd.value() - toStart) / 2);

    const double position = from.position.value();
    // If the end has already been passed there is only the rest of the track
    const double end = position < from.end.value() ? from.end.value() : from.trackEnd.value();
    fadeSeconds = std::clamp(fadeSeconds,
            0.0,
            std::max(kMinFadeSeconds, seconds(from, end - position)));

    Plan plan;
    plan.style = Style::Fade;
    const double begin = now ? position
                             : std::max(position, end - frames(from, fadeSeconds));
    plan.fromBegin = FramePos(begin);
    plan.fromSwap = plan.fromBegin;
    plan.fromEnd = FramePos(std::min(begin + frames(from, fadeSeconds), from.trackEnd.value()));
    plan.toStart = FramePos(toStart);
    return plan;
}

double loudness(const Bar& bar) {
    const auto limited = [](double value) {
        return std::max(value, kMinDecibels);
    };
    return 0.5 * limited(bar.low) + 0.25 * limited(bar.mid) + 0.25 * limited(bar.high);
}

bool hasDrums(const std::vector<Bar>& bars, int bar) {
    return bar >= 0 && bar < static_cast<int>(bars.size()) &&
            bars[bar].drums >= kMinDrums;
}

/// Highest value of a band between two positions in seconds
class Bands {
  public:
    Bands(const Waveform& waveform, double sampleRate)
            : m_waveform(waveform),
              // The waveform has two channels
              m_valuesPerSecond(sampleRate / waveform.getAudioVisualRatio()) {
    }

    int index(double second) const {
        return std::clamp(static_cast<int>(std::round(second * m_valuesPerSecond)),
                0,
                m_waveform.getDataSize() / 2 - 1);
    }

    double second(int index) const {
        return index / m_valuesPerSecond;
    }

    int low(int index) const {
        return std::max(m_waveform.getLow(2 * index), m_waveform.getLow(2 * index + 1));
    }

    int high(int index) const {
        return std::max(m_waveform.getHigh(2 * index), m_waveform.getHigh(2 * index + 1));
    }

    /// How much louder a band gets around a beat
    template<typename Band>
    double attack(double beat, Band band) const {
        double before = 0;
        const int begin = index(beat - 0.10);
        const int end = index(beat - 0.03);
        for (int i = begin; i <= end; ++i) {
            before += static_cast<double>((this->*band)(i)) / (end - begin + 1);
        }
        double after = 0;
        for (int i = index(beat - 0.02); i <= index(beat + 0.07); ++i) {
            after = std::max(after, static_cast<double>((this->*band)(i)));
        }
        return std::max(0.0, after - before);
    }

  private:
    const Waveform& m_waveform;
    const double m_valuesPerSecond;
};

double medianOf(std::vector<double> values) {
    const auto middle = values.begin() + values.size() / 2;
    std::nth_element(values.begin(), middle, values.end());
    return *middle;
}

/// The first bar at or after the position, allowing it to be a bit late
int nextBar(const std::vector<Bar>& bars, FramePos position, double tolerance) {
    const auto it = std::find_if(bars.begin(), bars.end(), [&](const Bar& bar) {
        return bar.position.value() + tolerance >= position.value();
    });
    return static_cast<int>(it - bars.begin());
}

} // namespace

std::optional<TempoMatch> matchTempo(mixxx::Bpm fromBpm,
        mixxx::Bpm toBpm,
        double toRateRatio,
        bool canChangeOutgoing) {
    if (!fromBpm.isValid() || !toBpm.isValid() || toRateRatio <= 0) {
        return std::nullopt;
    }
    // Change required if the incoming track does it alone
    double best = 0;
    for (const double factor : {1.0, 0.5, 2.0}) {
        const double change = fromBpm.value() * factor / (toBpm.value() * toRateRatio);
        if (best == 0 || std::abs(std::log(change)) < std::abs(std::log(best))) {
            best = change;
        }
    }
    const double amount = std::exp(std::abs(std::log(best))) - 1.0;
    TempoMatch match;
    if (amount <= kMaxTempoChange) {
        match.toRateRatio = toRateRatio * best;
        return match;
    }
    if (canChangeOutgoing && amount <= kMaxSharedTempoChange) {
        match.fromFactor = 1.0 / std::sqrt(best);
        match.toRateRatio = toRateRatio * std::sqrt(best);
        return match;
    }
    return std::nullopt;
}

bool keysMatch(ChromaticKey first, ChromaticKey second) {
    return first == mixxx::track::io::key::INVALID ||
            second == mixxx::track::io::key::INVALID ||
            KeyUtils::getCompatibleKeys(first).contains(second);
}

double matchCost(mixxx::Bpm fromBpm,
        ChromaticKey fromKey,
        mixxx::Bpm toBpm,
        ChromaticKey toKey) {
    double cost = 0;
    if (fromBpm.isValid() && toBpm.isValid()) {
        double change = kMaxMatchCost;
        for (const double factor : {1.0, 0.5, 2.0}) {
            change = std::min(change,
                    std::abs(std::log(fromBpm.value() * factor / toBpm.value())));
        }
        const double percent = (std::exp(change) - 1) * 100;
        // Up to this much is hardly noticed
        cost += 0.5 * std::min(percent, 100 * kMaxTempoChange / 2);
        cost += 2 * std::max(0.0, percent - 100 * kMaxTempoChange / 2);
        if (percent > 100 * kMaxSharedTempoChange) {
            cost += kMaxMatchCost;
        }
    } else {
        cost += kMaxMatchCost / 2;
    }
    if (fromKey == mixxx::track::io::key::INVALID || toKey == mixxx::track::io::key::INVALID) {
        cost += 3;
    } else if (!keysMatch(fromKey, toKey)) {
        cost += 6;
    } else if (fromKey != toKey) {
        cost += 1;
    }
    return cost;
}

std::vector<Bar> findBars(
        const mixxx::Beats& beats, FramePos downbeat, FramePos trackEnd) {
    std::vector<Bar> bars;
    const auto add = [&bars, trackEnd](FramePos position) {
        if (position.value() >= 0 && position < trackEnd) {
            Bar bar;
            bar.position = position;
            bars.push_back(bar);
        }
    };

    auto it = beats.cfirstmarker();
    if (!beats.hasBars()) {
        it = beats.iteratorFrom(downbeat);
        const auto previous = std::prev(it);
        if (downbeat - *previous < *it - downbeat) {
            it = previous;
        }
    }
    const auto origin = it;
    while ((*it).value() >= 0) {
        it -= kBeatsPerBar;
    }
    for (; it != origin; it += kBeatsPerBar) {
        add(*it);
    }
    if (beats.hasBars()) {
        for (const mixxx::BeatMarker& marker : beats.getMarkers()) {
            const int count = std::max(1, marker.beatsTillNextMarker() / kBeatsPerBar);
            for (int i = 0; i < count; ++i) {
                add(*(it + i * kBeatsPerBar));
            }
            it += marker.beatsTillNextMarker();
        }
    }
    for (; *it < trackEnd; it += kBeatsPerBar) {
        add(*it);
    }
    return bars;
}

bool measureBars(const Track& track, std::vector<Bar>* pBars) {
    const ConstWaveformPointer pWaveform = track.getWaveform();
    if (!pWaveform || pBars->empty()) {
        return false;
    }
    const int dataSize = pWaveform->getDataSize();
    if (dataSize <= 0 || pWaveform->getCompletion() < dataSize ||
            pWaveform->getAudioVisualRatio() <= 0) {
        return false;
    }
    const auto index = [&](FramePos position) {
        return std::clamp(static_cast<int>(position.value() /
                                  pWaveform->getAudioVisualRatio()) *
                        2,
                0,
                dataSize);
    };
    const auto decibels = [](double sum, int count) {
        return 10 * std::log10(sum / std::max(1, count) + 0.01);
    };
    for (size_t i = 0; i < pBars->size(); ++i) {
        const int begin = index((*pBars)[i].position);
        const int end = i + 1 < pBars->size() ? index((*pBars)[i + 1].position) : dataSize;
        double low = 0;
        double mid = 0;
        double high = 0;
        for (int k = begin; k < end; ++k) {
            low += std::pow(pWaveform->getLow(k), 2);
            mid += std::pow(pWaveform->getMid(k), 2);
            high += std::pow(pWaveform->getHigh(k), 2);
        }
        (*pBars)[i].low = decibels(low, end - begin);
        (*pBars)[i].mid = decibels(mid, end - begin);
        (*pBars)[i].high = decibels(high, end - begin);
    }
    for (const auto pBand : {&Bar::low, &Bar::mid, &Bar::high}) {
        std::vector<double> values;
        for (const Bar& bar : *pBars) {
            values.push_back(bar.*pBand);
        }
        const auto median = values.begin() + values.size() / 2;
        std::nth_element(values.begin(), median, values.end());
        for (Bar& bar : *pBars) {
            bar.*pBand -= *median;
        }
    }

    const double sampleRate = track.getSampleRate().toDouble();
    if (sampleRate <= 0) {
        return true;
    }
    const Bands bands(*pWaveform, sampleRate);
    std::vector<double> kicks;
    std::vector<double> snares;
    for (size_t i = 0; i < pBars->size(); ++i) {
        const double begin = (*pBars)[i].position.value() / sampleRate;
        double length = 0;
        if (i + 1 < pBars->size()) {
            length = (*pBars)[i + 1].position.value() / sampleRate - begin;
        } else if (i > 0) {
            length = begin - (*pBars)[i - 1].position.value() / sampleRate;
        }
        double kick = 0;
        double snare = 0;
        for (int beat = 0; beat < kBeatsPerBar; ++beat) {
            const double position = begin + length * beat / kBeatsPerBar;
            kick += bands.attack(position, &Bands::low);
            snare += bands.attack(position, &Bands::high);
        }
        kicks.push_back(kick);
        snares.push_back(snare);
    }
    const double typicalKick = medianOf(kicks);
    const double typicalSnare = medianOf(snares);
    if (typicalKick <= 0 || typicalSnare <= 0) {
        return true;
    }
    for (size_t i = 0; i < pBars->size(); ++i) {
        Bar& bar = (*pBars)[i];
        const double begin = bar.position.value() / sampleRate;
        const double end = i + 1 < pBars->size()
                ? (*pBars)[i + 1].position.value() / sampleRate
                : begin;
        constexpr int kSteps = 16;
        for (int step = 0; step < kSteps && end > begin; ++step) {
            if (step % (kSteps / kBeatsPerBar) == 0) {
                continue;
            }
            const double position = begin + (end - begin) * step / kSteps;
            double hit = bands.attack(position, &Bands::low) / typicalKick;
            if (step % 2 == 1) {
                // A hi-hat or shaker may play eighths
                hit = std::max(hit, bands.attack(position, &Bands::high) / typicalSnare);
            }
            double& loudest = bar.offbeatHits[step * 2 / kSteps];
            loudest = std::max(loudest, hit * kBeatsPerBar);
        }
        bar.drums = 0.5 * std::min(kicks[i] / typicalKick, 1.5) +
                0.5 * std::min(snares[i] / typicalSnare, 1.5);
    }
    return true;
}

bool measureVocals(const Track& track, std::vector<Bar>* pBars) {
    const mixxx::VocalsPointer pVocals = track.getVocals();
    const double sampleRate = track.getSampleRate().toDouble();
    if (!pVocals || pBars->size() < 2 || sampleRate <= 0) {
        return false;
    }
    double beatSeconds = 0;
    for (size_t i = 0; i < pBars->size(); ++i) {
        const double begin = (*pBars)[i].position.value() / sampleRate;
        if (i + 1 < pBars->size()) {
            beatSeconds = ((*pBars)[i + 1].position.value() / sampleRate - begin) / kBeatsPerBar;
        }
        for (int beat = 0; beat < kBeatsPerBar; ++beat) {
            (*pBars)[i].vocals[beat] = pVocals->average(
                    begin + beat * beatSeconds, begin + (beat + 1) * beatSeconds);
            if (pVocals->hasBass()) {
                (*pBars)[i].bass[beat] = decibels(pVocals->bassEnergy(
                        begin + beat * beatSeconds, begin + (beat + 1) * beatSeconds));
            }
        }
    }
    std::vector<double> levels;
    for (const Bar& bar : *pBars) {
        levels.push_back(averageBass(bar.bass));
    }
    const double typical = medianOf(levels);
    for (Bar& bar : *pBars) {
        for (double& level : bar.bass) {
            level -= typical;
        }
    }
    return true;
}

std::optional<int> findFirstDrums(const std::vector<Bar>& bars, int firstBar) {
    for (int bar = firstBar; bar + 3 < static_cast<int>(bars.size()); ++bar) {
        if (hasDrums(bars, bar) && hasDrums(bars, bar + 1) &&
                (hasDrums(bars, bar + 2) || hasDrums(bars, bar + 3))) {
            return bar;
        }
    }
    return std::nullopt;
}

int findQuietIntro(const std::vector<Bar>& bars, int firstBar, int firstDrums) {
    int begin = firstDrums;
    while (begin > firstBar) {
        const Bar& bar = bars[begin - 1];
        if (bar.offbeatHits[0] > kMaxOffbeatHit ||
                (begin < firstDrums && bar.offbeatHits[1] > kMaxOffbeatHit)) {
            break;
        }
        --begin;
    }
    return begin;
}

std::optional<int> findDrumsEnd(const std::vector<Bar>& bars) {
    for (int bar = static_cast<int>(bars.size()) - 1; bar >= 3; --bar) {
        if (hasDrums(bars, bar) && hasDrums(bars, bar - 1) &&
                (hasDrums(bars, bar - 2) || hasDrums(bars, bar - 3))) {
            return bar + 1;
        }
    }
    return std::nullopt;
}

FramePos findFirstKick(const Track& track) {
    const mixxx::BeatsPointer pBeats = track.getBeats();
    const ConstWaveformPointer pWaveform = track.getWaveform();
    const double sampleRate = track.getSampleRate().toDouble();
    if (!pBeats || !pBeats->hasBars() || !pWaveform || sampleRate <= 0) {
        return {};
    }
    std::vector<Bar> bars = findBars(*pBeats,
            mixxx::audio::kStartFramePos,
            FramePos(track.getDuration() * sampleRate));
    if (!measureBars(track, &bars)) {
        return {};
    }
    const std::optional<int> bar = findFirstDrums(bars, 0);
    if (!bar) {
        return {};
    }
    // The cue must be right before the kick, not somewhere in its attack
    const Bands bands(*pWaveform, sampleRate);
    const double beat = bars[*bar].position.value() / sampleRate;
    const int begin = bands.index(beat - 0.04);
    const int end = bands.index(beat + 0.05);
    int peak = begin;
    for (int i = begin; i <= end; ++i) {
        if (bands.low(i) > bands.low(peak)) {
            peak = i;
        }
    }
    int start = peak;
    int lowest = bands.low(peak);
    for (int i = begin; i <= peak; ++i) {
        lowest = std::min(lowest, bands.low(i));
    }
    const double threshold = lowest + 0.3 * (bands.low(peak) - lowest);
    while (start > begin && bands.low(start - 1) > threshold) {
        --start;
    }
    if (start == begin) {
        // No clear attack
        return bars[*bar].position;
    }
    constexpr double kAheadSeconds = 0.004;
    return FramePos(std::max(0.0, (bands.second(start) - kAheadSeconds) * sampleRate))
            .toLowerFrameBoundary();
}

std::optional<int> findDrop(const std::vector<Bar>& bars, int firstBar) {
    constexpr int kBarsAfter = 4;
    const int last = std::min(firstBar + kMaxBreakBars,
            static_cast<int>(bars.size()) - 2 * kBarsAfter);
    std::optional<int> best;
    double bestRise = 0;
    double sumBefore = 0;
    double sumLowBefore = 0;
    for (int bar = firstBar + 1; bar <= last; ++bar) {
        sumBefore += loudness(bars[bar - 1]);
        sumLowBefore += std::max(bars[bar - 1].low, kMinDecibels);
        double rise = -sumBefore / (bar - firstBar);
        double lowRise = -sumLowBefore / (bar - firstBar);
        for (int i = 0; i < kBarsAfter; ++i) {
            rise += loudness(bars[bar + i]) / kBarsAfter;
            lowRise += std::max(bars[bar + i].low, kMinDecibels) / kBarsAfter;
        }
        const double required = lowRise >= kMinBassDropDecibels
                ? kMinDropDecibels
                : kMinDropDecibelsWithBass;
        // The change must happen right here
        const double step = loudness(bars[bar]) - loudness(bars[bar - 1]);
        if (rise >= required && rise > bestRise && step > 0.5 * kMinDropDecibels) {
            best = bar;
            bestRise = rise;
        }
    }
    return best;
}

std::vector<bool> findPhrases(const std::vector<Bar>& bars, int endBar) {
    std::array<double, kBarsPerPhrase> changes = {};
    const int size = static_cast<int>(bars.size());
    endBar = std::min(endBar, size - 1);
    for (int bar = std::max(2, endBar - kPhraseSearchBars); bar < endBar; ++bar) {
        for (const auto pBand : {&Bar::low, &Bar::mid, &Bar::high}) {
            const auto value = [&](int i) {
                return std::max(bars[i].*pBand, kMinDecibels);
            };
            changes[bar % kBarsPerPhrase] += std::abs(value(bar) + value(bar + 1) -
                    value(bar - 1) - value(bar - 2));
        }
    }
    const int phase = static_cast<int>(
            std::max_element(changes.begin(), changes.end()) - changes.begin());
    std::vector<bool> phrases(size);
    for (int bar = 0; bar < size; ++bar) {
        phrases[bar] = bar % kBarsPerPhrase == phase;
    }
    return phrases;
}

bool isShortMixGenre(const QString& genre, const QString& location) {
    static const QRegularExpression clubGenres(
            QStringLiteral("house|techno|trance|electro|dance|edm|club|hardstyle|"
                           "jumpstyle|rave|dubstep|drum ?(&|and|n) ?bass"),
            QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression shortMixGenres(
            QStringLiteral("funk|disco|motown|\\b(soul|boogie|jazz|reggae|ragga|"
                           "rap|hip[- ]?hop|r ?('?n'?|&|and) ?b)\\b"),
            QRegularExpression::CaseInsensitiveOption);
    QStringList names;
    if (!location.isEmpty()) {
        const QDir folder = QFileInfo(location).dir();
        names.append(folder.dirName());
        names.append(QFileInfo(folder.path()).dir().dirName());
    }
    names.append(genre);
    for (QString name : std::as_const(names)) {
        // Dancehall is no club music in this sense
        name.replace(QStringLiteral("dancehall"),
                QStringLiteral("reggae"),
                Qt::CaseInsensitive);
        if (name.contains(clubGenres)) {
            return false;
        }
        if (name.contains(shortMixGenres)) {
            return true;
        }
    }
    return false;
}

bool hasSteadyTempo(const std::vector<Bar>& bars) {
    std::vector<double> lengths;
    for (size_t i = 1; i < bars.size(); ++i) {
        lengths.push_back(bars[i].position - bars[i - 1].position);
    }
    if (static_cast<int>(lengths.size()) < 2 * kDefaultIntroBars) {
        return false;
    }
    const double typical = medianOf(lengths);
    const auto steady = std::count_if(
            lengths.begin(), lengths.end(), [typical](double length) {
                return std::abs(length / typical - 1) < kSteadyBarTolerance;
            });
    return steady >= kMinSteadyBars * lengths.size();
}

namespace {

/// Average of a range of bars. Silence and very loud bars don't count more than
/// necessary.
double average(const std::vector<Bar>& bars, double Bar::*pValue, int begin, int end) {
    begin = std::max(begin, 0);
    end = std::min(end, static_cast<int>(bars.size()));
    double sum = 0;
    for (int bar = begin; bar < end; ++bar) {
        sum += std::max(bars[bar].*pValue, kMinDecibels);
    }
    return end > begin ? sum / (end - begin) : 0;
}

double averageDrums(const std::vector<Bar>& bars, int begin, int end) {
    begin = std::max(begin, 0);
    end = std::min(end, static_cast<int>(bars.size()));
    double sum = 0;
    for (int bar = begin; bar < end; ++bar) {
        sum += std::min(bars[bar].drums, 1.2);
    }
    return end > begin ? sum / (end - begin) : 0;
}

/// How much the arrangement changes at the beginning of a bar
double changeAt(const std::vector<Bar>& bars, int bar) {
    constexpr double kDrumsWeight = 8;
    const int size = static_cast<int>(bars.size());
    double change = 0;
    for (const int reach : {1, 2, 4}) {
        if (bar < reach || bar + reach > size) {
            continue;
        }
        for (const auto pBand : {&Bar::low, &Bar::mid, &Bar::high}) {
            // Different kinds of silence are not interesting
            double difference = 0;
            for (int i = 0; i < reach; ++i) {
                difference += std::clamp(bars[bar + i].*pBand, -12.0, 12.0) -
                        std::clamp(bars[bar - 1 - i].*pBand, -12.0, 12.0);
            }
            change += std::abs(difference) / reach;
        }
        change += kDrumsWeight *
                std::abs(averageDrums(bars, bar, bar + reach) -
                        averageDrums(bars, bar - reach, bar));
    }
    return change;
}

/// In which bars (modulo kBarsPerPhrase) the phrases begin, judged by the
/// biggest changes between two bars.
/// @param favorite wins if there is no clear answer
int findPhrasePhase(const std::vector<Bar>& bars, int begin, int end, int favorite) {
    constexpr int kChanges = 12;
    begin = std::max(begin, 1);
    end = std::min(end, static_cast<int>(bars.size()));
    std::vector<std::pair<double, int>> changes;
    for (int bar = begin; bar < end; ++bar) {
        changes.emplace_back(changeAt(bars, bar), bar);
    }
    std::sort(changes.rbegin(), changes.rend());
    changes.resize(std::min<size_t>(changes.size(), kChanges));
    std::array<double, kBarsPerPhrase> phases = {};
    double sum = 0;
    for (const auto& [change, bar] : changes) {
        phases[bar % kBarsPerPhrase] += change;
        sum += change;
    }
    phases[favorite % kBarsPerPhrase] += 0.2 * sum;
    return static_cast<int>(
            std::max_element(phases.begin(), phases.end()) - phases.begin());
}

/// The same for the end of a track. A few tracks have an extra bar somewhere.
int findEndPhase(const std::vector<Bar>& bars, int endBar) {
    constexpr int kSearchBars = 68;
    const int usual = findPhrasePhase(
            bars, kBarsPerPhrase, endBar, findFirstDrums(bars, 0).value_or(0));
    return findPhrasePhase(bars, endBar - kSearchBars, endBar + 2, usual);
}

int roundUpToPhrase(int bar, int phase) {
    return bar + (phase - bar % kBarsPerPhrase + kBarsPerPhrase) % kBarsPerPhrase;
}

bool isClubTrack(const TrackInfo& track, mixxx::Bpm bpm) {
    return !track.prefersShortMixes && bpm.isValid() && bpm.value() >= kMinClubBpm &&
            hasSteadyTempo(track.bars);
}

/// Number of bars with drums right before a bar. A fill may be in between.
int countDrumBarsBefore(const std::vector<Bar>& bars, int bar) {
    int begin = bar;
    while (begin > 0 &&
            (hasDrums(bars, begin - 1) || hasDrums(bars, begin - 2) ||
                    hasDrums(bars, begin - 3))) {
        --begin;
    }
    return bar - begin;
}

} // namespace

std::optional<int> findIntroEnd(const std::vector<Bar>& bars, int firstBar) {
    constexpr int kSearchBars = 72;
    const int size = static_cast<int>(bars.size());
    const std::optional<int> firstDrums = findFirstDrums(bars, firstBar);
    if (!firstDrums || *firstDrums - firstBar > kMinIntroBars) {
        return std::nullopt;
    }
    const int first = *firstDrums;
    if (averageDrums(bars, first, first + kMinIntroBars) < kMinIntroDrums + 0.1) {
        return std::nullopt;
    }
    const int phase = findPhrasePhase(bars, first + kBarsPerPhrase, first + kSearchBars, first);
    std::optional<int> best;
    double bestChange = 0;
    int searchEnd = std::min(first + kMaxIntroBars, size - 2 * kBarsPerPhrase);
    for (int bar = roundUpToPhrase(first + kMinIntroBars - 1, phase); bar <= searchEnd;
            bar += kBarsPerPhrase) {
        if (averageDrums(bars, first, bar) < kMinIntroDrums) {
            break;
        }
        // The first break. There is often no kick in the last bar before it.
        const double drumsBefore = averageDrums(bars, bar - 6, bar - 1);
        const double drumsAfter = averageDrums(bars, bar, bar + kBarsPerPhrase);
        const bool isBreak = drumsBefore >= kMinIntroDrums &&
                (drumsAfter < kMinIntroDrums - 0.1 || drumsAfter < drumsBefore - 0.5 ||
                        averageDrums(bars, bar, bar + 2) < kMinIntroDrums / 2);
        const int end = bar + 2 * kBarsPerPhrase;
        const double mid = average(bars, &Bar::mid, bar, end);
        const double low = average(bars, &Bar::low, bar, end);
        const bool isMelody = mid >= kFullMidDecibels &&
                mid - average(bars, &Bar::mid, first, bar) >= kMinIntroStepDecibels;
        const bool isBass = low >= kFullLowDecibels && mid >= kFullMidDecibels - 0.7 &&
                low - average(bars, &Bar::low, first, bar) >= kMinIntroBassStepDecibels;
        if (!isBreak && !isMelody && !isBass) {
            continue;
        }
        const double change = changeAt(bars, bar);
        if (!best) {
            // Maybe the music has changed earlier than it seems, or the real
            // change comes a bit later.
            searchEnd = std::min(searchEnd, bar + 2 * kBarsPerPhrase);
        }
        if (change > bestChange) {
            best = bar;
            bestChange = change;
        }
        if (isBreak) {
            break;
        }
    }
    if (!best && averageDrums(bars, first, first + kDefaultIntroBars) >= kMinDrums + 0.1) {
        const bool isFull = average(bars, &Bar::mid, first, first + kDefaultIntroBars) >=
                kFullIntroDecibels;
        best = roundUpToPhrase(
                first + (isFull ? kMinIntroBars : kDefaultIntroBars) - 1, phase);
    }
    return best;
}

std::optional<int> findOutroStart(const std::vector<Bar>& bars, int endBar) {
    const int size = static_cast<int>(bars.size());
    endBar = std::min(endBar, size);
    const int phase = findEndPhase(bars, endBar);
    std::optional<int> best;
    for (int bar = endBar - kMinIntroBars + 1;
            bar > std::max(endBar - kMaxOutroBars, size / 2);
            --bar) {
        if (bar % kBarsPerPhrase != phase) {
            continue;
        }
        const double before = average(bars, &Bar::mid, bar - 2 * kBarsPerPhrase, bar);
        double loudestMid = kMinDecibels;
        double loudestLow = kMinDecibels;
        for (int i = bar; i + kBarsPerPhrase <= endBar; ++i) {
            loudestMid = std::max(loudestMid, average(bars, &Bar::mid, i, i + kBarsPerPhrase));
            loudestLow = std::max(loudestLow, average(bars, &Bar::low, i, i + kBarsPerPhrase));
        }
        const bool melodyEnds = before >= kFullMidDecibels - 0.2 &&
                before - average(bars, &Bar::mid, bar, endBar) >= kMinOutroStepDecibels &&
                loudestMid <= kFullMidDecibels + 0.3;
        const bool bassEnds = average(bars, &Bar::low, bar - 2 * kBarsPerPhrase, bar) >=
                        kFullLowDecibels - 0.5 &&
                loudestLow <= -kMinIntroBassStepDecibels;
        if (melodyEnds || bassEnds) {
            best = bar;
        }
    }
    return best;
}

double Plan::progressAt(FramePos position) const {
    if (position >= fromEnd) {
        return 1.0;
    }
    if (position <= fromBegin) {
        return 0.0;
    }
    if (beats <= 0) {
        return (position - fromBegin) / (fromEnd - fromBegin);
    }
    const double swap = static_cast<double>(leadBeats) / beats;
    if (position < fromSwap) {
        return swap * (position - fromBegin) / (fromSwap - fromBegin);
    }
    return swap + (1.0 - swap) * (position - fromSwap) / (fromEnd - fromSwap);
}

Plan makePlan(const TrackInfo& from,
        const TrackInfo& to,
        double transitionSeconds,
        bool now,
        bool keepToPosition) {
    const bool hasReliableBeats = from.hasReliableBeats && to.hasReliableBeats;
    if (!hasReliableBeats) {
        transitionSeconds = transitionSeconds > 0
                ? std::min(transitionSeconds, kMaxUnmatchedFadeSeconds)
                : kMaxUnmatchedFadeSeconds;
    }
    const Plan fade = makeFade(from, to, transitionSeconds, now, keepToPosition);
    if (!hasReliableBeats) {
        return fade;
    }
    if (!from.pBeats || !to.pBeats || from.bars.empty() || to.bars.empty()) {
        return fade;
    }
    const BeatCounter fromBeats(*from.pBeats, from.bars.front().position);
    const BeatCounter toBeats(*to.pBeats, to.bars.front().position);

    const SungBeats fromVocals(from, fromBeats);
    const SungBeats toVocals(to, toBeats);

    // Where the outgoing track is over. Don't mix while it fades out, unless
    // the user has set the end.
    const int firstBeat = fromBeats.nextBeat(from.position);
    int lastBeat = fromBeats.previousBeat(from.end);
    if (!from.outroStart.isValid()) {
        const int barCount = static_cast<int>(from.bars.size());
        const auto endBeforeBar = [&](int bar) {
            const int beat = fromBeats.closestBeat(from.bars[bar].position);
            // Too late if there is no time left for a mix before it
            if (beat - firstBeat >= kMinMixBeats + kBeatsPerBar) {
                lastBeat = std::min(lastBeat, beat);
            }
        };
        for (int bar = barCount - 1; bar >= barCount * 2 / 3; --bar) {
            if (loudness(from.bars[bar]) >= kFadedDecibels) {
                if (bar + 1 < barCount) {
                    endBeforeBar(bar + 1);
                }
                break;
            }
        }
        // Leave before the drums do. The part after them is only a melody that
        // nobody can dance to.
        const std::optional<int> drumsEnd = findDrumsEnd(from.bars);
        if (drumsEnd && *drumsEnd < barCount && *drumsEnd >= barCount / 3) {
            endBeforeBar(*drumsEnd);
        }
    }

    const mixxx::Bpm fromBpm = fromBeats.bpmAt(
            std::max(firstBeat, lastBeat - kMaxManualMixBeats), from.sampleRate);

    // The first bar of the incoming track
    int toFirstBar;
    int toBeat = 0;
    if (keepToPosition) {
        toBeat = toBeats.closestBeat(to.position);
        if (toBeats.position(toBeat).value() < 0) {
            ++toBeat;
        }
        toFirstBar = nextBar(to.bars, toBeats.position(toBeat), toBeats.halfBeatFrames(toBeat));
    } else {
        toFirstBar = nextBar(to.bars, to.start, toBeats.halfBeatFrames(0));
        if (toFirstBar < static_cast<int>(to.bars.size())) {
            toBeat = toBeats.closestBeat(to.bars[toFirstBar].position);
        }
    }
    if (toFirstBar >= static_cast<int>(to.bars.size())) {
        return fade;
    }
    const mixxx::Bpm toBpm = toBeats.bpmAt(toBeat, to.sampleRate);
    if (!fromBpm.isValid() || !toBpm.isValid() || lastBeat <= firstBeat) {
        return fade;
    }
    const double beatSeconds = 60.0 / (fromBpm.value() * from.rateRatio);

    const bool canChangeOutgoing = !now &&
            (from.tempoAdjusted || lastBeat - firstBeat > 2 * kTempoApproachBeats);
    const std::optional<TempoMatch> tempo =
            matchTempo(mixxx::Bpm(fromBpm.value() * from.rateRatio),
                    toBpm,
                    to.rateRatio,
                    canChangeOutgoing);

    // The incoming track takes over when all of its instruments are there
    Plan plan;
    plan.harmonic = keysMatch(from.key, to.key);
    int toSwapBeat = toBeat; // unknown
    int maxLead = now ? kMaxManualMixBeats : kMaxMixBeats;
    if (to.introEnd.isValid() && to.introEnd > toBeats.position(toBeat)) {
        // The markers set by the user are more accurate than any guess
        toSwapBeat = toBeats.closestBeat(to.introEnd);
    } else if (const std::optional<int> introEnd = !now && isClubTrack(to, toBpm)
                    ? findIntroEnd(to.bars, toFirstBar)
                    : std::nullopt) {
        // Drums made for mixing. The next part begins with the swap.
        plan.isClubIntro = true;
        const int firstDrums = findFirstDrums(to.bars, toFirstBar).value_or(toFirstBar);
        int swapBar = *introEnd;
        if (swapBar - firstDrums >= kDefaultIntroBars - 1 &&
                average(to.bars, &Bar::low, swapBar, swapBar + kTailBars) < kQuietLowDecibels) {
            // Followed by a break. Swap earlier, so that the outgoing track is
            // gone when it begins, and keep the energy until then.
            swapBar -= kTailBars;
        }
        toSwapBeat = toBeats.closestBeat(to.bars[swapBar].position);
        const int introBeats =
                toSwapBeat - toBeats.closestBeat(to.bars[firstDrums].position);
        // Whole phrases, but some tracks lack the very first bar
        const int extraBeats = introBeats % kBeatsPerPhrase;
        maxLead = std::min(kMaxClubLeadBeats,
                extraBeats == kBeatsPerPhrase - kBeatsPerBar ? introBeats
                                                             : introBeats - extraBeats);
    } else {
        const bool isClub = !now && isClubTrack(to, toBpm);
        const int maxIntroBeats = isClub ? kMaxMixedLeadBeats : kMaxIntroBeats;
        std::optional<int> drums = findFirstDrums(to.bars, toFirstBar);
        while (isClub && drums &&
                averageDrums(to.bars, *drums, *drums + kMinIntroBars) < kMinIntroDrums + 0.1) {
            // Only a few hits, nobody would dance to it
            drums = findFirstDrums(to.bars, *drums + 1);
        }
        if (drums && *drums > toFirstBar) {
            const int intro = findQuietIntro(to.bars, toFirstBar, *drums);
            const int introBeats = toBeats.closestBeat(to.bars[*drums].position) -
                    toBeats.closestBeat(to.bars[intro].position);
            if (plan.harmonic && introBeats >= kMinIntroBeats) {
                maxLead = std::min(maxLead, introBeats);
            } else if (!keepToPosition) {
                // Voices or hits that would clash, begin with the first kick
                toFirstBar = *drums;
                toBeat = toBeats.closestBeat(to.bars[toFirstBar].position);
                toSwapBeat = toBeat;
            }
        }
        const std::optional<int> drop = findDrop(to.bars, toFirstBar);
        if (drums && *drums > toFirstBar) {
            // Only vocals or a melody at the beginning. They are heard with the
            // drums of the outgoing track, up to the first kick.
            toSwapBeat = toBeats.closestBeat(to.bars[*drums].position);
            plan.isBreak = true;
            maxLead = std::min(maxLead, plan.harmonic ? maxIntroBeats : kBeatsPerBar);
        }
        if (drop && (!drums || *drop > *drums)) {
            // The bass comes even later
            const int dropBeat = toBeats.closestBeat(to.bars[*drop].position);
            if (!plan.isBreak || dropBeat - toSwapBeat <= maxIntroBeats) {
                if (plan.isBreak) {
                    maxLead += dropBeat - toSwapBeat;
                }
                toSwapBeat = dropBeat;
                plan.isBreak = true;
            }
        }
    }
    if (toSwapBeat <= toBeat) {
        toSwapBeat = toBeat;
        plan.isBreak = false;
    }

    int lead = 0;
    int tail = kCutBeats;
    const bool fromClubTrack = !now && isClubTrack(from, fromBpm);
    const double toSeconds = seconds(to, to.end - toBeats.position(toBeat));
    if (tempo && plan.isClubIntro) {
        plan.style = Style::Beatmatched;
        lead = fromClubTrack ? maxLead : std::min(maxLead, kMaxMixedLeadBeats);
        while (lead > kBeatsPerPhrase && lead * beatSeconds > toSeconds / 3) {
            lead -= kBeatsPerPhrase;
        }
        tail = fromClubTrack ? kMaxClubTailBeats : kMaxTailBeats;
    } else if (tempo) {
        plan.style = Style::Beatmatched;
        int beats = kMinMixBeats;
        while (beats < (now ? kMaxManualMixBeats : kMaxMixBeats) &&
                beats * beatSeconds < transitionSeconds) {
            beats *= 2;
        }
        // Leave enough of the incoming track for the transition after this one
        while (beats > kMinMixBeats && beats * beatSeconds > toSeconds / 3) {
            beats /= 2;
        }
        if (!plan.harmonic) {
            beats = std::min(beats, kMaxClashingBeats);
        }
        lead = beats / 2;
        // Without vocals there is no reason to wait if the melodies clash
        tail = std::min(beats / 2,
                plan.harmonic || fromVocals.isKnown() ? kMaxTailBeats
                                                      : kMaxClashingTailBeats);
        if (toSwapBeat > toBeat) {
            lead = std::min(toSwapBeat - toBeat, maxLead);
            if (lead * beatSeconds > toSeconds / 3) {
                lead = beats / 2;
            }
        }
    } else {
        plan.style = Style::Cut;
        // Don't leave the dance floor alone with a break
        if (!keepToPosition) {
            toBeat = plan.isClubIntro
                    ? toSwapBeat - std::min(maxLead, 2 * kBeatsPerPhrase)
                    : toSwapBeat;
        }
        toSwapBeat = toBeat;
        plan.isBreak = false;
        plan.isClubIntro = false;
    }

    // Find the place for it in the outgoing track
    const bool useOutro = from.outroStart.isValid() &&
            fromBeats.closestBeat(from.outroStart) >= firstBeat &&
            fromBeats.closestBeat(from.outroStart) + kMinMixBeats <= lastBeat;
    // How bad it is for the singers to swap the tracks at a beat
    constexpr double kEarlierCost = 0.1;
    const auto vocalCost = [&](int swapBeat, int lead, int tail) {
        constexpr double kInterruptedCost = 10;
        constexpr double kOverlapCost = 1;
        constexpr double kSungCost = 0.2;
        constexpr double kNoDrumsCost = 1;
        double cost = 0;
        // The line has to be over when the outgoing track is gone
        const bool isCut = plan.style == Style::Cut;
        const int lastLineEnd = swapBeat + (isCut ? 0 : tail - kBeatsPerBar / 2);
        if (!fromVocals.lineEnd(swapBeat, lastLineEnd)) {
            cost += kInterruptedCost;
        }
        const int toBeatAtSwap = toSwapBeat > toBeat ? toSwapBeat : toBeat + lead;
        for (int beat = -lead; beat < tail; ++beat) {
            if (fromVocals[swapBeat + beat] && toVocals[toBeatAtSwap + beat]) {
                cost += kOverlapCost;
            }
        }
        cost += kSungCost * fromVocals.count(swapBeat, swapBeat + tail);
        // Don't leave in a break either
        for (int beat = std::min(lead, kBeatsPerPhrase); beat > 0; beat -= kBeatsPerBar) {
            const int bar = nextBar(from.bars,
                    fromBeats.position(swapBeat - beat),
                    fromBeats.halfBeatFrames(swapBeat - beat));
            if (!hasDrums(from.bars, bar)) {
                cost += kNoDrumsCost;
            }
        }
        return cost;
    };
    const auto findSwap = [&](int lead, int tail) -> std::optional<int> {
        const auto fits = [&](int swapBeat) {
            return swapBeat - lead >= firstBeat && swapBeat + tail <= lastBeat;
        };
        const int barCount = static_cast<int>(from.bars.size());
        if (now) {
            const int bar = nextBar(from.bars, from.position, 0);
            if (bar >= barCount) {
                return std::nullopt;
            }
            const int swapBeat = fromBeats.closestBeat(from.bars[bar].position) + lead;
            return fits(swapBeat) ? std::make_optional(swapBeat) : std::nullopt;
        }
        if (useOutro) {
            const int swapBeat = fromBeats.closestBeat(from.outroStart) + lead;
            return fits(swapBeat) ? std::make_optional(swapBeat) : std::nullopt;
        }
        const int endBar = nextBar(from.bars, fromBeats.position(lastBeat), 0);
        const std::vector<bool> phrases = findPhrases(from.bars, endBar);
        std::optional<int> anyBar;
        std::optional<int> best;
        double bestCost = 0;
        int latest = 0;
        for (int bar = barCount - 1; bar >= 0; --bar) {
            const int swapBeat = fromBeats.closestBeat(from.bars[bar].position);
            if (!fits(swapBeat)) {
                continue;
            }
            if (!anyBar) {
                anyBar = swapBeat;
            }
            if (!phrases[bar]) {
                continue;
            }
            if (!fromVocals.isKnown()) {
                return swapBeat;
            }
            if (!best) {
                latest = swapBeat;
            } else if (latest - swapBeat > kMaxBeatsForVocals) {
                break;
            }
            const double cost = vocalCost(swapBeat, lead, tail) +
                    kEarlierCost * (latest - swapBeat);
            if (!best || cost < bestCost) {
                best = swapBeat;
                bestCost = cost;
            }
        }
        return best ? best : anyBar;
    };
    // Like on a big stage: the new track takes over when the last big part of the
    // old one is over, not after its outro.
    const auto findClubSwap = [&]() -> std::optional<int> {
        const int endBar = nextBar(from.bars, fromBeats.position(lastBeat), 0);
        const std::optional<int> outro = findOutroStart(from.bars, endBar);
        int swapBar = 0;
        if (!outro && !plan.isClubIntro) {
            return std::nullopt;
        } else if (!outro) {
            // It is loud until the end, take the last phrases as outro
            swapBar = endBar - kMaxClubTailBeats / kBeatsPerBar;
            const int phase = findEndPhase(from.bars, endBar);
            while (swapBar > 0 && swapBar % kBarsPerPhrase != phase) {
                --swapBar;
            }
        } else {
            swapBar = *outro;
            if (plan.isBreak) {
                // The drums of the outro replace those that are still missing
                const int introBars = lead / kBeatsPerBar;
                while (swapBar < *outro + introBars &&
                        swapBar + 2 * kBarsPerPhrase <= endBar) {
                    swapBar += kBarsPerPhrase;
                }
            }
        }
        for (const int minLead : {2 * kBeatsPerPhrase, kBeatsPerPhrase, kMinMixBeats}) {
            for (int bar = swapBar; bar + 1 < endBar; bar += kBarsPerPhrase) {
                const int beat = fromBeats.closestBeat(from.bars[bar].position);
                if (beat + kCutBeats > lastBeat) {
                    break;
                }
                int possibleLead = std::min(lead, beat - firstBeat);
                if (plan.isClubIntro) {
                    // New drums in a break would spoil it
                    possibleLead = std::min(possibleLead,
                            kBeatsPerBar * countDrumBarsBefore(from.bars, bar));
                }
                if (possibleLead < lead && possibleLead > kBeatsPerPhrase) {
                    // Start with the first beat of a phrase
                    const int step = possibleLead >= 2 * kBeatsPerPhrase
                            ? 2 * kBeatsPerPhrase
                            : kBeatsPerPhrase;
                    possibleLead = possibleLead / step * step;
                }
                if (possibleLead >= std::min(lead, minLead)) {
                    lead = possibleLead / kBeatsPerBar * kBeatsPerBar;
                    tail = std::min(tail, (lastBeat - beat) / kBeatsPerBar * kBeatsPerBar);
                    return beat;
                }
            }
        }
        return std::nullopt;
    };
    std::optional<int> swapBeat;
    if (fromClubTrack && !useOutro) {
        swapBeat = findClubSwap();
    }
    if (!swapBeat) {
        swapBeat = findSwap(lead, tail);
    }
    while (!swapBeat && lead + tail > kMinMixBeats) {
        // It is too late for a full transition, look for a shorter one
        if (tail > kCutBeats) {
            tail = std::max(kCutBeats, tail / 2 / kBeatsPerBar * kBeatsPerBar);
        } else {
            lead = std::max(kCutBeats, lead / 2 / kBeatsPerBar * kBeatsPerBar);
        }
        swapBeat = findSwap(lead, tail);
    }
    if (!swapBeat) {
        return fade;
    }
    if (toSwapBeat > toBeat) {
        toBeat = std::max(toBeat, toSwapBeat - lead);
    }

    // Beats with two singers, relative to the swap
    const auto countOverlap = [&](int begin, int end) {
        int overlap = 0;
        for (int beat = begin; beat < end; ++beat) {
            overlap += fromVocals[*swapBeat + beat] && toVocals[toBeat + lead + beat] ? 1 : 0;
        }
        return overlap;
    };
    if (plan.style == Style::Beatmatched && !now && !plan.isClubIntro &&
            lead > kBeatsPerBar && 3 * countOverlap(-lead, 0) > lead) {
        // Two singers at once for the whole mix would be a mess. Go from one
        // line to the next within a bar then.
        lead = kBeatsPerBar;
        if (toSwapBeat > toBeat) {
            toBeat = toSwapBeat - lead;
        } else if (*swapBeat + 2 * kBeatsPerBar <= lastBeat) {
            // The new track starts with the phrase
            *swapBeat += lead;
            tail = std::max(kBeatsPerBar, tail - lead);
        }
    }

    // Let the singer finish the line, then hand over
    plan.handoverEnd = std::min<double>(kHandoverBeats, tail);
    if (plan.style == Style::Beatmatched) {
        const int endOfLine =
                fromVocals.lineEnd(*swapBeat, *swapBeat + tail).value_or(*swapBeat + tail) -
                *swapBeat;
        plan.isSinging = endOfLine > 0;
        if (plan.isSinging) {
            // If there is no end it becomes quiet slowly
            plan.handoverEnd = std::min<double>(endOfLine + 1, tail);
            plan.handoverBegin = endOfLine >= tail - 1
                    ? 0.25 * tail
                    : std::max(0.0, plan.handoverEnd - kHandoverBeats / 2);
        }
        constexpr int kMaxOverlap = kBeatsPerBar / 2;
        const int endOfHandover = static_cast<int>(plan.handoverEnd);
        plan.voicesClash = countOverlap(-lead, endOfHandover) > kMaxOverlap;
        if (plan.voicesClash && countOverlap(0, endOfHandover) > kMaxOverlap) {
            // The new singer takes over with the first beat of a line, or with
            // the swap if the line has begun before it
            int newVoice = 0;
            for (int beat = std::max(-kBeatsPerBar, 3 - lead); beat < endOfHandover; ++beat) {
                const int toVoice = toBeat + lead + beat;
                if (toVocals[toVoice] && !toVocals[toVoice - 1]) {
                    newVoice = beat;
                    break;
                }
            }
            plan.handoverEnd = newVoice;
            plan.handoverBegin = std::max<double>(newVoice - kHandoverBeats, -lead);
        } else if (plan.voicesClash && !plan.isSinging) {
            // The old singer is quiet from the swap on
            plan.handoverBegin = -kHandoverBeats / 2;
            plan.handoverEnd = 1;
        }
    }

    if (plan.style == Style::Beatmatched && from.hasVocals && to.hasVocals) {
        // Stay longer if it is still missing at the end of the mix
        const int maxBassSwap = now ? 0
                : plan.isClubIntro  ? kMaxClubTailBeats
                                    : kMaxTailBeats;
        const int latest = std::max(tail, std::min(maxBassSwap + kBeatsPerBar, lastBeat - *swapBeat)) -
                kBeatsPerBar;
        plan.bassSwap = findBassSwap(plan,
                lead,
                latest / kBeatsPerBar * kBeatsPerBar,
                MissingBass(from, fromBeats, *swapBeat),
                MissingBass(to, toBeats, toBeat + lead));
        tail = std::max(tail, plan.bassSwap + kBeatsPerBar);
    }

    plan.beats = lead + tail;
    plan.leadBeats = lead;
    plan.toStart = toBeats.position(toBeat);
    plan.fromBegin = fromBeats.position(*swapBeat - lead);
    plan.fromSwap = fromBeats.position(*swapBeat);
    plan.fromEnd = fromBeats.position(*swapBeat + tail);
    if (plan.toStart.value() < 0) {
        return fade;
    }
    if (tempo) {
        plan.fromTempoFactor = tempo->fromFactor;
        plan.fromTempoBegin = fromBeats.position(*swapBeat - lead - kTempoApproachBeats);
        plan.toRateRatio = tempo->toRateRatio;
    }
    return plan;
}

Levels incomingLevels(const Plan& plan, double progress, bool hasStems) {
    Levels levels;
    switch (plan.style) {
    case Style::Beatmatched: {
        // Beats since the swap, negative before
        const double beat = progress * plan.beats - plan.leadBeats;
        const double lead = plan.leadBeats;
        const double swap = ramp(beat, 0.0, 1.0);
        const double bass = ramp(beat, plan.bassSwap, plan.bassSwap + 1.0);
        const double handover = ramp(beat, plan.handoverBegin, plan.handoverEnd);
        if (plan.isClubIntro) {
            // Drums that become part of the old track, clearly audible after a
            // few bars, but without bass. Then everything.
            const double mid = plan.harmonic ? 0.85 : 0.6;
            levels.volume = ramp(beat, -lead, -lead + 4.0) *
                    (0.8 + 0.2 * ramp(beat, -lead, -0.6 * lead));
            levels.mid = mid + (1.0 - mid) * (plan.voicesClash ? handover : swap);
            levels.low = bass;
            levels.stems[kStemBass] = bass;
            break;
        }
        levels.volume = ramp(beat, -lead, -lead + (plan.isBreak ? 1.0 : 4.0));
        if (hasStems) {
            levels.stems[kStemBass] = bass;
            if (plan.isBreak) {
                levels.stems[kStemVocals] = ramp(beat, -lead + 2.0, -lead + 3.0);
            } else {
                // Melody first, then the drums, then the bass and the vocals
                levels.stems[kStemDrums] = ramp(beat, -0.5 * lead, -0.5 * lead + 1.0);
                levels.stems[kStemVocals] = std::max(0.0, 2 * handover - 1);
            }
        } else {
            levels.low = bass;
            if (plan.isBreak) {
                levels.mid = 0.8 + 0.2 * swap;
            } else {
                levels.mid = plan.harmonic && !plan.voicesClash
                        ? 0.5 + 0.5 * ramp(beat, -0.5 * lead, 0.0)
                        : 0.2 + 0.8 * handover;
                levels.high = 0.6 + 0.4 * ramp(beat, -0.7 * lead, 0.0);
            }
        }
    } break;
    case Style::Cut:
        break;
    case Style::Fade:
        levels.volume = ramp(progress, 0.0, 0.5);
        break;
    }
    return levels;
}

Levels outgoingLevels(const Plan& plan, double progress, bool hasStems) {
    Levels levels;
    switch (plan.style) {
    case Style::Beatmatched: {
        const double beat = progress * plan.beats - plan.leadBeats;
        const double lead = plan.leadBeats;
        const double tail = plan.beats - plan.leadBeats;
        const double swap = ramp(beat, 0.0, 1.0);
        const double bass = ramp(beat, plan.bassSwap, plan.bassSwap + 1.0);
        const double handover = ramp(beat, plan.handoverBegin, plan.handoverEnd);
        levels.volume = 1.0 -
                ramp(beat,
                        std::max<double>(plan.bassSwap,
                                std::min(std::max(0.25 * tail, plan.handoverBegin),
                                        0.75 * tail)),
                        tail);
        if (hasStems) {
            // The vocals are gone before those of the incoming track start
            levels.stems[kStemVocals] = 1.0 -
                    (plan.isBreak ? ramp(beat, -lead, -lead + 2.0)
                                  : std::min(1.0, 2 * handover));
            levels.stems[kStemBass] = 1.0 - bass;
            levels.stems[kStemDrums] = 1.0 - swap;
            levels.stems[kStemMelody] = 1.0 - ramp(beat, 0.0, 0.9 * tail);
        } else {
            levels.low = 1.0 - bass;
            if (plan.harmonic && !plan.isSinging && !plan.voicesClash) {
                levels.mid = 1.0 - 0.7 * ramp(beat, 0.0, 0.5 * tail);
            } else {
                levels.mid = 1.0 - 0.9 * handover;
            }
            levels.high = 1.0 - 0.6 * ramp(beat, 0.0, 0.7 * tail);
        }
    } break;
    case Style::Cut:
        // Beats with different tempos must not be heard together
        levels.volume = 1.0 - ramp(progress, 0.0, 1.0 / kCutBeats);
        if (hasStems) {
            levels.stems[kStemBass] = 0.0;
        } else {
            levels.low = 0.0;
        }
        break;
    case Style::Fade:
        levels.volume = 1.0 - ramp(progress, 0.5, 1.0);
        break;
    }
    return levels;
}

FramePos findLastLoudPosition(const Track& track, FramePos trackEnd) {
    const ConstWaveformPointer pWaveform = track.getWaveformSummary();
    if (!pWaveform || !trackEnd.isValid()) {
        return {};
    }
    const int dataSize = pWaveform->getDataSize();
    if (dataSize <= 0 || pWaveform->getCompletion() < dataSize) {
        return {};
    }

    // Average level of up to 200 equally long parts of the track
    constexpr int kParts = 200;
    if (dataSize < kParts) {
        return {};
    }
    std::vector<double> levels(kParts);
    for (int part = 0; part < kParts; ++part) {
        const int begin = static_cast<int>(static_cast<qint64>(dataSize) * part / kParts);
        const int end = static_cast<int>(static_cast<qint64>(dataSize) * (part + 1) / kParts);
        double sum = 0;
        for (int i = begin; i < end; ++i) {
            sum += pWaveform->getAll(i);
        }
        levels[part] = sum / (end - begin);
    }
    std::vector<double> sorted = levels;
    std::nth_element(sorted.begin(), sorted.begin() + kParts / 2, sorted.end());
    const double threshold = sorted[kParts / 2] * 0.4;
    if (threshold <= 0) {
        return {};
    }
    // The result must not cut off more than the last third of the track
    for (int part = kParts - 1; part >= kParts * 2 / 3; --part) {
        if (levels[part] >= threshold) {
            return FramePos(trackEnd.value() * (part + 1) / kParts);
        }
    }
    return {};
}

DeckControls::SavedControl::SavedControl(const QString& group, const QString& item)
        : proxy(std::make_unique<ControlProxy>(
                  group, item, nullptr, ControlFlag::AllowMissingOrInvalid)),
          original(proxy->get()) {
}

void DeckControls::SavedControl::scale(double factor) {
    const double value = original * factor;
    if (proxy->valid() && proxy->get() != value) {
        proxy->set(value);
    }
}

void DeckControls::SavedControl::restore() {
    scale(1.0);
}

namespace {
QString eqGroup(const QString& group) {
    return QStringLiteral("[EqualizerRack1_%1_Effect1]").arg(group);
}
} // namespace

DeckControls::DeckControls(const QString& group)
        : m_volume(group, QStringLiteral("volume")),
          m_eqEnabled(eqGroup(group), QStringLiteral("enabled")),
          m_low(eqGroup(group), QStringLiteral("parameter1")),
          m_mid(eqGroup(group), QStringLiteral("parameter2")),
          m_high(eqGroup(group), QStringLiteral("parameter3")),
          m_rateRatio(group, QStringLiteral("rate_ratio")),
          m_keylock(group, QStringLiteral("keylock")),
          m_quantize(group, QStringLiteral("quantize")),
          m_syncEnabled(group,
                  QStringLiteral("sync_enabled"),
                  nullptr,
                  ControlFlag::AllowMissingOrInvalid),
          m_syncLeader(group,
                  QStringLiteral("sync_leader"),
                  nullptr,
                  ControlFlag::AllowMissingOrInvalid),
          m_hasStems(false) {
    const ControlProxy stemCount(group,
            QStringLiteral("stem_count"),
            nullptr,
            ControlFlag::AllowMissingOrInvalid);
    if (stemCount.valid() && static_cast<int>(stemCount.get()) == kStemCount) {
        m_hasStems = true;
        for (int i = 1; i <= kStemCount; ++i) {
            m_stems.emplace_back(
                    QStringLiteral("%1_Stem%2]").arg(group.chopped(1)).arg(i),
                    QStringLiteral("volume"));
        }
    }
}

void DeckControls::setLevels(const Levels& levels) {
    m_volume.scale(levels.volume);
    if (m_hasStems) {
        for (int i = 0; i < kStemCount; ++i) {
            m_stems[i].scale(levels.stems[i]);
        }
        return;
    }
    if (m_eqEnabled.proxy->valid() && !m_eqEnabled.proxy->toBool()) {
        // The equalizers may be bypassed in the preferences when an external
        // mixer is used.
        m_eqEnabled.proxy->set(1.0);
    }
    m_low.scale(levels.low);
    m_mid.scale(levels.mid);
    m_high.scale(levels.high);
}

void DeckControls::restoreLevels() {
    m_volume.restore();
    m_low.restore();
    m_mid.restore();
    m_high.restore();
    m_eqEnabled.restore();
    for (auto& stem : m_stems) {
        stem.restore();
    }
}

void DeckControls::setRateRatio(double rateRatio) {
    m_rateRatio.proxy->set(rateRatio);
}

void DeckControls::enableKeylock() {
    m_keylock.proxy->set(1.0);
}

void DeckControls::restoreRateRatio() {
    m_rateRatio.restore();
    m_keylock.restore();
}

void DeckControls::inheritOriginalTempo(const DeckControls& other) {
    m_rateRatio.original = other.m_rateRatio.original;
    m_keylock.original = other.m_keylock.original;
}

void DeckControls::lead() {
    m_syncLeader.set(1.0);
}

void DeckControls::follow() {
    enableKeylock();
    // Starting on the beat requires quantize
    m_quantize.proxy->set(1.0);
    m_syncEnabled.set(1.0);
}

void DeckControls::stopSync() {
    m_syncEnabled.set(0.0);
    m_quantize.restore();
}

// static
void DeckControls::disableVinylControl(const QString& group) {
    ControlProxy enabled(group,
            QStringLiteral("vinylcontrol_enabled"),
            nullptr,
            ControlFlag::AllowMissingOrInvalid);
    if (enabled.valid() && enabled.toBool()) {
        enabled.set(0.0);
    }
}

} // namespace djmix
