#pragma once

#include <QString>
#include <array>
#include <memory>
#include <optional>
#include <vector>

#include "audio/frame.h"
#include "audio/types.h"
#include "control/controlproxy.h"
#include "proto/keys.pb.h"
#include "track/beats.h"
#include "track/track_decl.h"

/// Building blocks of the "DJ mix" Auto DJ transition: where to mix two
/// tracks, and how to move the faders, equalizers and stems while doing so.
namespace djmix {

/// Highest tempo change that is applied to the incoming track alone. If this
/// is not enough both tracks meet halfway, up to kMaxSharedTempoChange. No
/// track is ever changed by more than kMaxTempoChange.
constexpr double kMaxTempoChange = 0.04;
constexpr double kMaxSharedTempoChange =
        (1.0 + kMaxTempoChange) * (1.0 + kMaxTempoChange) - 1.0;
/// Length of the tempo change of the outgoing track ahead of the transition
constexpr int kTempoApproachBeats = 32;

enum class Style {
    /// Tempo and beats are matched, the basses are swapped on the first beat of
    /// a phrase.
    Beatmatched,
    /// The tempos are too far apart: the new track starts on a phrase while
    /// the old one is cut off on the same beat.
    Cut,
    /// At least one track has no beatgrid: plain fade.
    Fade,
};

/// Loudness of a bar in dB, compared to the typical bar of the track
struct Bar {
    mixxx::audio::FramePos position;
    double low = 0;
    double mid = 0;
    double high = 0;
    /// Strength of kick and snare, 1.0 is typical for the track
    double drums = 1.0;
    /// Loudest hit between the beats, in the first and second half of the bar.
    /// 1.0 is a typical kick or snare of the track.
    std::array<double, 2> offbeatHits = {};
    /// Probability that somebody is singing, for each beat
    std::array<double, 4> vocals = {};
    /// Level of the kick and the bass in dB, for each beat. 0 is typical for the
    /// track. Other than low this ignores everything that is a bit higher.
    std::array<double, 4> bass = {};
};

struct TrackInfo {
    mixxx::BeatsPointer pBeats;
    /// The beats have been found in the music. Otherwise only the tempo is
    /// known, e.g. from the file tags, but not where the beats are.
    bool hasReliableBeats = true;
    mixxx::track::io::key::ChromaticKey key = mixxx::track::io::key::INVALID;
    mixxx::audio::SampleRate sampleRate;
    double rateRatio = 1.0;
    /// The tempo has already been changed for the upcoming transition.
    /// This is not included in rateRatio.
    bool tempoAdjusted = false;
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
    /// All bars of the track. Empty if there are no beats.
    std::vector<Bar> bars;
    /// Bar::vocals and Bar::bass have been filled in
    bool hasVocals = false;
    /// Funk, disco, soul or hip-hop: not made for long mixes
    bool prefersShortMixes = false;
};

struct Plan {
    Style style = Style::Fade;
    /// Number of beats of the outgoing track, 0 for Style::Fade
    int beats = 0;
    /// Number of beats before the swap, when the incoming track takes over
    int leadBeats = 0;
    /// The incoming track starts with a break (or only drums, or vocals), all
    /// instruments come in at the swap.
    bool isBreak = false;
    /// The incoming track starts with drums that are made for mixing. Its next
    /// part begins at the swap.
    bool isClubIntro = false;
    /// Melodies and basses of both tracks may be heard at the same time
    bool harmonic = true;
    mixxx::audio::FramePos fromBegin;
    mixxx::audio::FramePos fromSwap;
    mixxx::audio::FramePos fromEnd;
    mixxx::audio::FramePos toStart;
    /// The tempo of the outgoing track is multiplied with this before the mix
    double fromTempoFactor = 1.0;
    /// Where to start with it
    mixxx::audio::FramePos fromTempoBegin;
    /// Rate ratio of the incoming track, only valid for Style::Beatmatched
    double toRateRatio = 1.0;

    /// When the melody and the voice of the incoming track take over, in beats
    /// after the swap. This lets a singer finish the line.
    double handoverBegin = 0;
    double handoverEnd = 1;
    /// When the bass changes over, in beats after the swap. Not 0 if there would
    /// be a hole without any bass.
    int bassSwap = 0;
    /// The outgoing track is singing after the swap
    bool isSinging = false;
    /// Both tracks are singing, only one of them may be heard
    bool voicesClash = false;

    /// 0 at fromBegin, 1 at fromEnd
    double progressAt(mixxx::audio::FramePos position) const;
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

struct TempoMatch {
    /// Change of the outgoing track, 1.0 if the incoming one does it alone
    double fromFactor = 1.0;
    double toRateRatio = 1.0;
};

/// How to bring both tracks to the same tempo, also accepting half and double
/// tempo. Returns nullopt if this requires a too big change.
std::optional<TempoMatch> matchTempo(mixxx::Bpm fromBpm,
        mixxx::Bpm toBpm,
        double toRateRatio,
        bool canChangeOutgoing);

/// Finds all bars of a track.
/// @param downbeat used if the beats don't know about bars
std::vector<Bar> findBars(const mixxx::Beats& beats,
        mixxx::audio::FramePos downbeat,
        mixxx::audio::FramePos trackEnd);

/// Whether the keys are the same, or neighbors on the circle of fifths. Unknown
/// keys are supposed to match.
bool keysMatch(mixxx::track::io::key::ChromaticKey first,
        mixxx::track::io::key::ChromaticKey second);

/// How badly a track fits after another one, 0 is perfect. More than
/// kMaxMatchCost means that the tempos are too far apart for a real mix.
constexpr double kMaxMatchCost = 100;
double matchCost(mixxx::Bpm fromBpm,
        mixxx::track::io::key::ChromaticKey fromKey,
        mixxx::Bpm toBpm,
        mixxx::track::io::key::ChromaticKey toKey);

/// Fills in the loudness and drums of all bars. Does nothing if there is no
/// complete waveform yet, and returns false.
bool measureBars(const Track& track, std::vector<Bar>* pBars);

/// Fills in where somebody sings, and the bass. Returns false if that is not
/// known.
bool measureVocals(const Track& track, std::vector<Bar>* pBars);

/// The bar where all instruments come in after a break at the beginning.
/// Returns nullopt if the track starts without a break.
std::optional<int> findDrop(const std::vector<Bar>& bars, int firstBar);

/// The first bar with drums that go on, at or after firstBar. Returns nullopt
/// if there are none.
std::optional<int> findFirstDrums(const std::vector<Bar>& bars, int firstBar);

/// The first bar of the part before firstDrums that can be played over the drums
/// of another track. Single hits between the beats would clash with them. A
/// fill right before the first drums is welcome.
int findQuietIntro(const std::vector<Bar>& bars, int firstBar, int firstDrums);

/// The bar after the last one with drums. Many tracks end with a melody only.
std::optional<int> findDrumsEnd(const std::vector<Bar>& bars);

/// Whether a track belongs to a genre with short mixes, like funk or hip-hop.
/// The names of its folders are more reliable than the genre in the file tags.
bool isShortMixGenre(const QString& genre, const QString& location);

/// The tempo comes from a machine or computer
bool hasSteadyTempo(const std::vector<Bar>& bars);

/// The bar where the drums at the beginning of a club track are followed by the
/// first big part or the first break. Returns nullopt if it doesn't start with
/// drums.
std::optional<int> findIntroEnd(const std::vector<Bar>& bars, int firstBar);

/// The bar where the last big part of a club track ends, before endBar. Returns
/// nullopt if it is loud until the end.
std::optional<int> findOutroStart(const std::vector<Bar>& bars, int endBar);

/// The first kick of a track that is on the first beat of a bar. Returns an
/// invalid position if the track has not been analyzed or has no drums.
mixxx::audio::FramePos findFirstKick(const Track& track);

/// For each bar whether a new phrase of 4 bars starts there, judged by the
/// changes of the arrangement in the bars up to endBar.
std::vector<bool> findPhrases(const std::vector<Bar>& bars, int endBar);

/// Club tracks are mixed as long as the intro of the incoming track, up to 128
/// beats, so that it ends together with the last big part of the outgoing track.
///
/// @param transitionSeconds desired length of other mixes, rounded up to 8, 16,
/// 32 or 64 beats
/// @param now start with the next bar instead of near the end of the track
/// @param keepToPosition start the incoming track with the beat closest to its
/// current position instead of its beginning
///
/// Never matches the beats of tracks without reliable beats, they would clash.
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
    /// Without key lock another tempo would detune the track
    void enableKeylock();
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
