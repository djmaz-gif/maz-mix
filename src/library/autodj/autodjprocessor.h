#pragma once

#include <QObject>
#include <QSet>
#include <QString>
#include <QTimer>
#include <memory>
#include <vector>

#include "audio/frame.h"
#include "control/controlproxy.h"
#include "control/controlpushbutton.h"
#include "control/pollingcontrolproxy.h"
#include "engine/channels/enginechannel.h"
#include "library/autodj/djmix.h"
#include "library/playlisttablemodel.h"
#include "preferences/usersettings.h"
#include "track/track_decl.h"
#include "util/class.h"
#include "util/parented_ptr.h"

class TrackCollectionManager;
class PlayerManagerInterface;
class BaseTrackPlayer;
typedef QList<QModelIndex> QModelIndexList;

class DeckAttributes : public QObject {
    Q_OBJECT
  public:
    DeckAttributes(int index,
            BaseTrackPlayer* pPlayer);
    virtual ~DeckAttributes();

    bool isLeft() const {
        return m_orientation.get() == static_cast<double>(EngineChannel::LEFT);
    }

    bool isRight() const {
        return m_orientation.get() == static_cast<double>(EngineChannel::RIGHT);
    }

    bool isPlaying() const {
        return m_play.toBool();
    }

    void stop() {
        m_play.set(0.0);
    }

    void play() {
        m_play.set(1.0);
    }

    double playPosition() const {
        return m_playPos.get();
    }

    void setPlayPosition(double playpos) {
        m_playPos.set(playpos);
    }

    bool isRepeat() const {
        return m_repeat.toBool();
    }

    void setRepeat(bool enabled) {
        m_repeat.set(enabled ? 1.0 : 0.0);
    }

    mixxx::audio::FramePos introStartPosition() const {
        return mixxx::audio::FramePos::fromEngineSamplePosMaybeInvalid(m_introStartPos.get());
    }

    mixxx::audio::FramePos introEndPosition() const {
        return mixxx::audio::FramePos::fromEngineSamplePosMaybeInvalid(m_introEndPos.get());
    }

    mixxx::audio::FramePos outroStartPosition() const {
        return mixxx::audio::FramePos::fromEngineSamplePosMaybeInvalid(m_outroStartPos.get());
    }

    mixxx::audio::FramePos outroEndPosition() const {
        return mixxx::audio::FramePos::fromEngineSamplePosMaybeInvalid(m_outroEndPos.get());
    }

    mixxx::audio::SampleRate sampleRate() const {
        return mixxx::audio::SampleRate::fromDouble(m_sampleRate.get());
    }

    mixxx::audio::FramePos trackEndPosition() const {
        return mixxx::audio::FramePos::fromEngineSamplePosMaybeInvalid(m_trackSamples.get());
    }

    double rateRatio() const {
        return m_rateRatio.get();
    }

    TrackPointer getLoadedTrack() const;

  signals:
    void playChanged(DeckAttributes* pDeck, bool playing);
    void playPositionChanged(DeckAttributes* pDeck, double playPosition);
    void introStartPositionChanged(DeckAttributes* pDeck, double introStartPosition);
    void introEndPositionChanged(DeckAttributes* pDeck, double introEndPosition);
    void outroStartPositionChanged(DeckAttributes* pDeck, double outtroStartPosition);
    void outroEndPositionChanged(DeckAttributes* pDeck, double outroEndPosition);
    void trackLoaded(DeckAttributes* pDeck, TrackPointer pTrack);
    void loadingTrack(DeckAttributes* pDeck, TrackPointer pNewTrack, TrackPointer pOldTrack);
    void playerEmpty(DeckAttributes* pDeck);
    void rateChanged(DeckAttributes* pDeck);
    /// New beats or a new waveform for the loaded track
    void trackAnalyzed(DeckAttributes* pDeck);
    void orientationChanged(DeckAttributes* pDeck);

  private slots:
    void slotPlayPosChanged(double v);
    void slotPlayChanged(double v);
    void slotIntroStartPositionChanged(double v);
    void slotIntroEndPositionChanged(double v);
    void slotOutroStartPositionChanged(double v);
    void slotOutroEndPositionChanged(double v);
    void slotTrackLoaded(TrackPointer pTrack);
    void slotLoadingTrack(TrackPointer pNewTrack, TrackPointer pOldTrack);
    void slotPlayerEmpty();
    void slotRateChanged(double v);
    void slotTrackAnalyzed();
    void slotOrientationChanged(double v);

  public:
    int index;
    QString group;
    double startPos;     // Set in toDeck nature
    double fadeBeginPos; // set in fromDeck nature
    double fadeEndPos;   // set in fromDeck nature
    bool isFromDeck;
    bool loading; // The data is inconsistent during loading a deck
    /// Only set while the deck is used by a DJ mix transition, or while it is
    /// returning to its original tempo afterwards.
    std::unique_ptr<djmix::DeckControls> pMixControls;

  private:
    ControlProxy m_orientation;
    ControlProxy m_playPos;
    ControlProxy m_play;
    ControlProxy m_repeat;
    ControlProxy m_introStartPos;
    ControlProxy m_introEndPos;
    ControlProxy m_outroStartPos;
    ControlProxy m_outroEndPos;
    ControlProxy m_trackSamples;
    ControlProxy m_sampleRate;
    ControlProxy m_rateRatio;
    BaseTrackPlayer* m_pPlayer;
    QMetaObject::Connection m_beatsConnection;
    QMetaObject::Connection m_waveformConnection;
    QMetaObject::Connection m_vocalsConnection;
};

class AutoDJProcessor : public QObject {
    Q_OBJECT
  public:
    enum AutoDJState {
        ADJ_IDLE = 0,
        ADJ_LEFT_FADING,
        ADJ_RIGHT_FADING,
        ADJ_ENABLE_P1LOADED,
        ADJ_ENABLE_P1PLAYING,
        ADJ_DISABLED
    };

    enum AutoDJError {
        ADJ_OK = 0,
        ADJ_IS_INACTIVE,
        ADJ_QUEUE_EMPTY,
        ADJ_BOTH_DECKS_PLAYING,
        ADJ_UNUSED_DECK_PLAYING,
        ADJ_NOT_TWO_DECKS
    };

    enum class TransitionMode {
        FullIntroOutro,
        FadeAtOutroStart,
        FixedFullTrack,
        FixedSkipSilence,
        FixedStartCenterSkipSilence,
        DjMix
    };

    AutoDJProcessor(QObject* pParent,
            UserSettingsPointer pConfig,
            PlayerManagerInterface* pPlayerManager,
            TrackCollectionManager* pTrackCollectionManager,
            int iAutoDJPlaylistId);
    virtual ~AutoDJProcessor() = default;

    AutoDJState getState() const {
        return m_eState;
    }

    double getTransitionTime() const {
        return m_transitionTime;
    }

    TransitionMode getTransitionMode() const {
        return m_transitionMode;
    }

    PlaylistTableModel* getTableModel() const {
        return m_pAutoDJTableModel;
    }

    bool nextTrackLoaded();

    void setTransitionTime(int seconds);

    void setTransitionMode(TransitionMode newMode);

    AutoDJError shufflePlaylist(const QModelIndexList& selectedIndices);
    AutoDJError skipNext();
    /// @param hurry don't wait for the analysis of the tracks
    void fadeNow(bool hurry = false);
    AutoDJError toggleAutoDJ(bool enable);

  signals:
#ifdef __STEM__
    void loadTrackToPlayer(TrackPointer pTrack,
            const QString& group,
            mixxx::StemChannelSelection stemMask,
            bool play);
#else
    void loadTrackToPlayer(TrackPointer pTrack, const QString& group, bool play);
#endif
    void autoDJStateChanged(AutoDJProcessor::AutoDJState state);
    void autoDJError(AutoDJProcessor::AutoDJError error);
    void transitionTimeChanged(int time);
    void randomTrackRequested(int tracksToAdd);

  private slots:
    void crossfaderChanged(double value);
    void playerPositionChanged(DeckAttributes* pDeck, double position);
    void playerPlayChanged(DeckAttributes* pDeck, bool playing);
    void playerIntroStartChanged(DeckAttributes* pDeck, double position);
    void playerIntroEndChanged(DeckAttributes* pDeck, double position);
    void playerOutroStartChanged(DeckAttributes* pDeck, double position);
    void playerOutroEndChanged(DeckAttributes* pDeck, double position);
    void playerTrackLoaded(DeckAttributes* pDeck, TrackPointer pTrack);
    void playerLoadingTrack(DeckAttributes* pDeck, TrackPointer pNewTrack, TrackPointer pOldTrack);
    void playerEmpty(DeckAttributes* pDeck);
    void playerRateChanged(DeckAttributes* pDeck);
    void playerTrackAnalyzed(DeckAttributes* pDeck);
    void playerOrientationChanged(DeckAttributes* pDeck);
    void playlistFirstTrackChanged();

    void controlEnableChangeRequest(double value);
    void controlFadeNow(double value);
    void controlShuffle(double value);
    void controlSkipNext(double value);
    void controlAddRandomTrack(double value);
    void slotNumberOfDecksChanged(int decks);

  protected:
    // The following virtual signal wrappers are used for testing
    virtual void emitLoadTrackToPlayer(TrackPointer pTrack, const QString& group, bool play) {
        emit loadTrackToPlayer(pTrack, group,
#ifdef __STEM__
                mixxx::StemChannelSelection(),
#endif
                play);
    }
    virtual void emitAutoDJStateChanged(AutoDJProcessor::AutoDJState state) {
        emit autoDJStateChanged(state);
    }

  private:
    // Gets or sets the crossfader position while normalizing it so that -1 is
    // all the way mixed to the left side and 1 is all the way mixed to the
    // right side. (prevents AutoDJ logic from having to check for hamster mode
    // every time)
    double getCrossfader() const;
    void setCrossfader(double value);

    // Following functions return seconds computed from samples or -1 if
    // track in deck has invalid sample rate (<= 0)
    double getIntroStartSecond(DeckAttributes* pDeck);
    double getIntroEndSecond(DeckAttributes* pDeck);
    double getOutroStartSecond(DeckAttributes* pDeck);
    double getOutroEndSecond(DeckAttributes* pDeck);
    double getFirstSoundSecond(DeckAttributes* pDeck);
    double getLastSoundSecond(DeckAttributes* pDeck);
    double getEndSecond(DeckAttributes* pDeck);
    double framePositionToSeconds(mixxx::audio::FramePos position, DeckAttributes* pDeck);

    TrackPointer getNextTrackFromQueue();
    /// Loads the track of the queue that fits best after the playing one, or the
    /// first one if the user wants that.
    bool loadNextTrackFromQueue(const DeckAttributes& pDeck, bool play = false);
    /// What is needed to find a good next track
    struct Match {
        mixxx::Bpm bpm;
        mixxx::track::io::key::ChromaticKey key = mixxx::track::io::key::INVALID;
    };
    bool isSmartOrderEnabled() const;
    Match matchInQueue(int row) const;
    /// Returns -1 if there is no other track
    int findBestMatchInQueue(const Match& previous, const QSet<int>& excludedRows) const;
    void moveBestMatchToTopOfQueue(const DeckAttributes& deck);
    void calculateTransition(DeckAttributes* pFromDeck,
            DeckAttributes* pToDeck,
            bool seekToStartPoint);
    djmix::TrackInfo djMixTrackInfo(DeckAttributes* pDeck) const;
    /// Applies a djmix::Plan to the decks.
    void calculateDjMix(DeckAttributes* pFromDeck,
            DeckAttributes* pToDeck,
            bool now,
            bool seekToStartPoint);
    /// Makes a new plan, e.g. because more is known about the tracks now
    void recalculateDjMix(DeckAttributes* pFromDeck, DeckAttributes* pToDeck);
    /// False if the track still has to be analyzed before its beats can be used
    bool hasReliableBeats(const Track& track) const;
    /// Analyzes the next tracks of the queue ahead of time for the DJ mix
    void analyzeUpcomingTracks();
    /// Sets the tempo of the waiting deck, so that it is right from the start
    void prepareDjMixTempo(DeckAttributes* pToDeck);
    /// Brings the outgoing track slowly to the tempo of the upcoming mix
    void updateTempoApproach(DeckAttributes* pDeck, double playPosition);
    void startDjMix(DeckAttributes* pFromDeck, DeckAttributes* pToDeck);
    void updateDjMix(DeckAttributes* pFromDeck,
            DeckAttributes* pToDeck,
            double fromPlayPosition);
    void finishDjMix(DeckAttributes* pFromDeck, DeckAttributes* pToDeck);
    /// Slowly returns to the original tempo after a DJ mix
    void updateTempoReturn(DeckAttributes* pDeck, double playPosition);
    /// Puts back all controls that a DJ mix has moved
    void releaseDjMix();
    /// Moves the crossfader to the side of the playing deck. The DJ mix uses the
    /// channel faders instead, and keeps the crossfader centered. This way both
    /// decks remain audible on an external mixer when Auto DJ is disabled.
    void setCrossfaderToDeck(const DeckAttributes& deck);
    void useFixedFadeTime(
            DeckAttributes* pFromDeck,
            DeckAttributes* pToDeck,
            double fromDeckSecond,
            double fadeEndSecond,
            double toDeckStartSecond);
    DeckAttributes* getLeftDeck();
    DeckAttributes* getRightDeck();
    DeckAttributes* getOtherDeck(const DeckAttributes* pThisDeck);
    DeckAttributes* getFromDeck();

    // Removes the track loaded to the player group from the top of the AutoDJ
    // queue if it is present.
    bool removeLoadedTrackFromTopOfQueue(const DeckAttributes& deck);

    // Removes the provided track from the top of the AutoDJ queue if it is
    // present.
    bool removeTrackFromTopOfQueue(TrackPointer pTrack);
    void maybeFillRandomTracks();
    UserSettingsPointer m_pConfig;
    parented_ptr<PlaylistTableModel> m_pAutoDJTableModel;

    AutoDJState m_eState;
    double m_transitionProgress;
    double m_transitionTime; // the desired value set by the user
    TransitionMode m_transitionMode;
    bool m_crossfaderStartCenter;

    djmix::Plan m_djMixPlan;
    /// True while a DJ mix transition is running
    bool m_djMixActive;
    /// The user wants the DJ mix to start with the next bar
    bool m_djMixNow;
    bool m_movingBestMatch;
    bool m_removingFirstTrack;
    /// Moved to the top of the queue by the user
    TrackId m_firstTrackOfUser;
    /// The user has already started the incoming track, leave its levels alone
    bool m_djMixToDeckWasPlaying;
    /// The stopped deck that already has the tempo of the next DJ mix
    DeckAttributes* m_pPreparedDeck;
    /// The deck that is changing its tempo ahead of the next DJ mix
    DeckAttributes* m_pTempoApproachDeck;
    double m_tempoApproachFromRate;
    /// Deck that is returning to its original tempo
    DeckAttributes* m_pTempoReturnDeck;
    double m_tempoReturnBegin;
    double m_tempoReturnEnd;
    double m_tempoReturnFromRate;
    /// "Fade now" has been requested, but the beats are not known yet
    QTimer m_fadeWhenAnalyzed;
    QSet<TrackId> m_analyzedAhead;
    /// Keeps the waveforms of the next tracks in memory. Otherwise they would
    /// have to wait for the analyzer again after they have been loaded.
    std::vector<TrackPointer> m_upcomingTracks;

    PlayerManagerInterface* m_pPlayerManager;
    std::vector<std::unique_ptr<DeckAttributes>> m_decks;

    ControlProxy m_coCrossfader;
    PollingControlProxy m_coCrossfaderReverse;

    ControlPushButton m_shufflePlaylist;
    ControlPushButton m_skipNext;
    ControlPushButton m_addRandomTrack;
    ControlPushButton m_fadeNow;
    ControlPushButton m_enabledAutoDJ;

    DISALLOW_COPY_AND_ASSIGN(AutoDJProcessor);
};
