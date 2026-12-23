#include "library/autodj/djmix.h"

#include <algorithm>
#include <cmath>
#include <vector>

#include "track/track.h"
#include "util/math.h"
#include "waveform/waveform.h"

namespace djmix {

namespace {

using mixxx::audio::FramePos;

constexpr int kBeatsPerBar = 4;
constexpr int kBeatsPerPhrase = 16;
constexpr int kMinMixBeats = 8;
constexpr int kMaxMixBeats = 64;
constexpr int kMaxManualMixBeats = 16;
constexpr int kCutBeats = 4;
constexpr double kDefaultFadeSeconds = 8.0;
constexpr double kMinFadeSeconds = 0.2;

constexpr int kStemDrums = 0;
constexpr int kStemBass = 1;
constexpr int kStemMelody = 2;
constexpr int kStemVocals = 3;
constexpr int kStemCount = 4;

/// Rises from 0 to 1 while progress moves from begin to end.
double ramp(double progress, double begin, double end) {
    return std::clamp((progress - begin) / (end - begin), 0.0, 1.0);
}

int floorToMultiple(int value, int step) {
    return static_cast<int>(std::floor(static_cast<double>(value) / step)) * step;
}

int ceilToMultiple(int value, int step) {
    return static_cast<int>(std::ceil(static_cast<double>(value) / step)) * step;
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
    plan.fromEnd = FramePos(std::min(begin + frames(from, fadeSeconds), from.trackEnd.value()));
    plan.toStart = FramePos(toStart);
    return plan;
}

} // namespace

std::optional<double> matchingRateRatio(
        mixxx::Bpm fromBpm, mixxx::Bpm toBpm, double toRateRatio) {
    if (!fromBpm.isValid() || !toBpm.isValid() || toRateRatio <= 0) {
        return std::nullopt;
    }
    std::optional<double> best;
    double bestChange = kMaxTempoChange;
    for (const double factor : {1.0, 0.5, 2.0}) {
        const double rateRatio = fromBpm.value() * factor / toBpm.value();
        const double change = std::abs(rateRatio / toRateRatio - 1.0);
        if (change <= bestChange) {
            best = rateRatio;
            bestChange = change;
        }
    }
    return best;
}

Plan makePlan(const TrackInfo& from,
        const TrackInfo& to,
        double transitionSeconds,
        bool now,
        bool keepToPosition) {
    const Plan fade = makeFade(from, to, transitionSeconds, now, keepToPosition);
    if (!from.pBeats || !to.pBeats) {
        return fade;
    }

    const BeatCounter fromBeats(*from.pBeats,
            from.downbeat.isValid() ? from.downbeat : from.start);
    const BeatCounter toBeats(*to.pBeats,
            to.downbeat.isValid() ? to.downbeat : to.start);

    // The incoming track starts with a bar
    int toBeat;
    if (keepToPosition) {
        toBeat = toBeats.closestBeat(to.position);
    } else {
        toBeat = toBeats.closestBeat(to.start);
        if (to.downbeat.isValid()) {
            toBeat = ceilToMultiple(toBeat, kBeatsPerBar);
        }
    }
    while (toBeats.position(toBeat).value() < 0) {
        toBeat += keepToPosition ? 1 : kBeatsPerBar;
    }

    const int firstBeat = fromBeats.nextBeat(from.position);
    const int lastBeat = fromBeats.previousBeat(from.end);
    const mixxx::Bpm fromBpm = fromBeats.bpmAt(
            std::max(firstBeat, lastBeat - kMaxManualMixBeats), from.sampleRate);
    const mixxx::Bpm toBpm = toBeats.bpmAt(toBeat, to.sampleRate);
    if (!fromBpm.isValid() || !toBpm.isValid()) {
        return fade;
    }
    const double beatSeconds = 60.0 / (fromBpm.value() * from.rateRatio);

    Plan plan;
    plan.toStart = toBeats.position(toBeat);

    int beats;
    if (matchingRateRatio(mixxx::Bpm(fromBpm.value() * from.rateRatio),
                toBpm,
                to.rateRatio)) {
        plan.style = Style::Beatmatched;
        beats = kMinMixBeats;
        while (beats < kMaxMixBeats && beats * beatSeconds < transitionSeconds) {
            beats *= 2;
        }
        // The markers set by the user are more accurate than any guess
        if (to.introEnd.isValid() && to.introEnd > plan.toStart) {
            const double introSeconds = seconds(to, to.introEnd - plan.toStart);
            beats = std::clamp(
                    static_cast<int>(std::round(introSeconds / beatSeconds / kBeatsPerBar)) *
                            kBeatsPerBar,
                    kMinMixBeats,
                    kMaxMixBeats);
        }
        if (now) {
            beats = std::min(beats, kMaxManualMixBeats);
        }
        // Leave enough of the incoming track for the transition after this one
        const double toSeconds = seconds(to, to.end - plan.toStart);
        while (beats > kMinMixBeats && beats * beatSeconds > toSeconds / 3) {
            beats = std::max(kMinMixBeats, beats / 2);
        }
    } else {
        plan.style = Style::Cut;
        beats = kCutBeats;
    }
    const int minBeats = std::min(beats, kMinMixBeats);

    int beginBeat;
    if (now) {
        beginBeat = ceilToMultiple(firstBeat, kBeatsPerBar);
    } else if (from.outroStart.isValid() &&
            fromBeats.closestBeat(from.outroStart) >= firstBeat) {
        beginBeat = fromBeats.closestBeat(from.outroStart);
    } else {
        beginBeat = floorToMultiple(lastBeat - beats, kBeatsPerPhrase);
        if (beginBeat < firstBeat) {
            // It is too late for a full transition, look for a shorter one
            beginBeat = ceilToMultiple(firstBeat, kBeatsPerPhrase);
            if (beginBeat + minBeats > lastBeat) {
                beginBeat = ceilToMultiple(firstBeat, kBeatsPerBar);
            }
        }
    }
    if (beginBeat + beats > lastBeat) {
        beats = floorToMultiple(lastBeat - beginBeat, kBeatsPerBar);
    }
    if (beats < minBeats) {
        return fade;
    }

    plan.beats = beats;
    plan.fromBegin = fromBeats.position(beginBeat);
    plan.fromEnd = fromBeats.position(beginBeat + beats);
    return plan;
}

Levels incomingLevels(const Plan& plan, double progress, bool hasStems) {
    Levels levels;
    switch (plan.style) {
    case Style::Beatmatched: {
        const double swapEnd = 0.5 + 1.0 / plan.beats;
        levels.volume = ramp(progress, 0.0, 0.15);
        if (hasStems) {
            // Melody first, then the drums, then the bass and the vocals
            levels.stems[kStemDrums] = ramp(progress, 0.2, 0.25);
            levels.stems[kStemBass] = ramp(progress, 0.5, swapEnd);
            levels.stems[kStemVocals] = ramp(progress, 0.5, swapEnd);
        } else {
            levels.low = ramp(progress, 0.5, swapEnd);
            levels.mid = 0.5 + 0.5 * ramp(progress, 0.3, 0.6);
            levels.high = 0.6 + 0.4 * ramp(progress, 0.2, 0.5);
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
        const double swapEnd = 0.5 + 1.0 / plan.beats;
        levels.volume = 1.0 - ramp(progress, 0.7, 1.0);
        if (hasStems) {
            // The vocals are gone before those of the incoming track start
            levels.stems[kStemVocals] = 1.0 - ramp(progress, 0.35, 0.5);
            levels.stems[kStemBass] = 1.0 - ramp(progress, 0.5, swapEnd);
            levels.stems[kStemDrums] = 1.0 - ramp(progress, 0.5, swapEnd);
            levels.stems[kStemMelody] = 1.0 - ramp(progress, 0.6, 0.95);
        } else {
            levels.low = 1.0 - ramp(progress, 0.5, swapEnd);
            levels.mid = 1.0 - 0.7 * ramp(progress, 0.5, 0.8);
            levels.high = 1.0 - 0.6 * ramp(progress, 0.55, 0.85);
        }
    } break;
    case Style::Cut:
        levels.volume = 1.0 - ramp(progress, 0.0, 1.0);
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
    // Without key lock the matched tempo would detune the track
    m_keylock.proxy->set(1.0);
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
