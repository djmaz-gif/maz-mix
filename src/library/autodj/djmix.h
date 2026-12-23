#pragma once

#include <QString>
#include <array>
#include <memory>
#include <optional>
#include <vector>

#include "audio/frame.h"
#include "audio/types.h"
#include "control/controlproxy.h"
#include "track/beats.h"
#include "track/track_decl.h"

/// Building blocks of the "DJ mix" Auto DJ transition: where to mix two
/// tracks, and how to move the faders, equalizers and stems while doing so.
namespace djmix {

/// Highest tempo change that is applied to the incoming track.
constexpr double kMaxTempoChange = 0.08;

enum class Style {
    /// Tempo and beats are matched, the basses are swapped halfway.
    Beatmatched,
    /// The tempos are too far apart: the new track starts on a phrase while
    /// the old one leaves within a few beats.
    Cut,
    /// At least one track has no beatgrid: plain fade.
    Fade,
};

struct TrackInfo {
    mixxx::BeatsPointer pBeats;
    mixxx::audio::SampleRate sampleRate;
    double rateRatio = 1.0;
    mixxx::audio::FramePos position;
    mixxx::audio::FramePos trackEnd;
    /// A position known to be on the first beat of a bar, e.g. a hot cue.
    mixxx::audio::FramePos downbeat;
    /// First sound or intro start, always valid.
    mixxx::audio::FramePos start;
    /// Only valid if set by the user.
    mixxx::audio::FramePos introEnd;
    /// Only valid if set by the user.
    mixxx::audio::FramePos outroStart;
    /// Last position with a significant level, always valid.
    mixxx::audio::FramePos end;
};

struct Plan {
    Style style = Style::Fade;
    /// Number of beats of the outgoing track, 0 for Style::Fade
    int beats = 0;
    mixxx::audio::FramePos fromBegin;
    mixxx::audio::FramePos fromEnd;
    mixxx::audio::FramePos toStart;
};

/// Positions of all levels relative to the values the user has set, 0..1
struct Levels {
    double volume = 1.0;
    double low = 1.0;
    double mid = 1.0;
    double high = 1.0;
    /// Drums, bass, melody, vocals
    std::array<double, 4> stems = {1.0, 1.0, 1.0, 1.0};
};

/// The rate ratio at which the incoming track runs at the tempo of the
/// outgoing one, also accepting half and double tempo. Returns nullopt if
/// this requires changing the tempo by more than kMaxTempoChange.
std::optional<double> matchingRateRatio(mixxx::Bpm fromBpm, mixxx::Bpm toBpm, double toRateRatio);

/// @param transitionSeconds desired length, rounded up to 8, 16, 32 or 64 beats
/// @param now start with the next bar instead of near the end of the track
/// @param keepToPosition start the incoming track with the beat closest to its
/// current position instead of its beginning
Plan makePlan(const TrackInfo& from,
        const TrackInfo& to,
        double transitionSeconds,
        bool now,
        bool keepToPosition);

/// @param progress 0..1
Levels incomingLevels(const Plan& plan, double progress, bool hasStems);
Levels outgoingLevels(const Plan& plan, double progress, bool hasStems);

/// The last position before the track fades out, estimated from the waveform
/// overview. Returns an invalid position if there is no analyzed waveform.
mixxx::audio::FramePos findLastLoudPosition(
        const Track& track, mixxx::audio::FramePos trackEnd);

/// Moves the controls of one deck and puts them back afterwards.
class DeckControls {
  public:
    explicit DeckControls(const QString& group);

    bool hasStems() const {
        return m_hasStems;
    }

    double originalRateRatio() const {
        return m_rateRatio.original;
    }

    double rateRatio() const {
        return m_rateRatio.proxy->get();
    }

    void setLevels(const Levels& levels);
    void restoreLevels();

    void setRateRatio(double rateRatio);
    void restoreRateRatio();

    /// Take over the tempo to return to, in case the deck is still playing with
    /// the tempo of a previous transition.
    void inheritOriginalTempo(const DeckControls& other);

    void lead();
    void follow();
    void stopSync();

    /// Vinyl control would fight against the automatic mix
    static void disableVinylControl(const QString& group);

  private:
    struct SavedControl {
        SavedControl(const QString& group, const QString& item);
        void scale(double factor);
        void restore();

        std::unique_ptr<ControlProxy> proxy;
        double original;
    };

    SavedControl m_volume;
    SavedControl m_eqEnabled;
    SavedControl m_low;
    SavedControl m_mid;
    SavedControl m_high;
    SavedControl m_rateRatio;
    SavedControl m_keylock;
    SavedControl m_quantize;
    ControlProxy m_syncEnabled;
    ControlProxy m_syncLeader;
    std::vector<SavedControl> m_stems;
    bool m_hasStems;
};

} // namespace djmix
