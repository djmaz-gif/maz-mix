#include "library/autodj/autodjprocessor.h"

#include <algorithm>
#include <cmath>

#include "analyzer/analyzerbeats.h"
#include "analyzer/plugins/analyzermazbeats.h"
#include "engine/channels/enginedeck.h"
#include "library/rekordbox/rekordboxconstants.h"
#include "mixer/basetrackplayer.h"
#include "mixer/playermanager.h"
#include "moc_autodjprocessor.cpp"
#include "preferences/beatdetectionsettings.h"
#include "track/keyutils.h"
#include "track/track.h"
#include "util/logger.h"
#include "util/math.h"

namespace {
const mixxx::Logger kLogger("AutoDJ");
const QString kPreferenceGroup = QStringLiteral("[Auto DJ]");
const QString kControlGroup = QStringLiteral("[AutoDJ]");
const char* kTransitionPreferenceName = "Transition";
const char* kTransitionModePreferenceName = "TransitionMode";
constexpr double kTransitionPreferenceDefault = 10.0;
constexpr double kKeepPosition = -1.0;
// Duration of the return to the original tempo after a DJ mix
constexpr double kTempoReturnSeconds = 20.0;
// How many tracks of the queue are analyzed ahead of time for the DJ mix
constexpr int kAnalyzeAheadTracks = 3;
// The next track is chosen among this many tracks of the queue
constexpr int kMaxMatchedTracks = 200;
constexpr double kMatchCostPerRow = 0.1;
// A DJ mix that would start later than this needs a new plan
constexpr double kMaxLateSeconds = 0.1;
// "Fade now" doesn't wait longer than this for the beats
constexpr int kMaxAnalysisWaitMillis = 90000;

// A track needs to be longer than two callbacks to not stop AutoDJ
constexpr double kMinimumTrackDurationSec = 0.2;

const char* autoDJStateName(AutoDJProcessor::AutoDJState state) {
    switch (state) {
    case AutoDJProcessor::ADJ_IDLE:
        return "IDLE";
    case AutoDJProcessor::ADJ_LEFT_FADING:
        return "LEFT_FADING";
    case AutoDJProcessor::ADJ_RIGHT_FADING:
        return "RIGHT_FADING";
    case AutoDJProcessor::ADJ_ENABLE_P1LOADED:
        return "ENABLE_P1LOADED";
    case AutoDJProcessor::ADJ_ENABLE_P1PLAYING:
        return "ENABLE_P1PLAYING";
    case AutoDJProcessor::ADJ_DISABLED:
        return "DISABLED";
    }
    return "UNKNOWN";
}

// True when the from-deck has reached its fade point, or the engine has
// stopped it at EOF before playposition caught up to 1.0 / fadeBeginPos.
bool fromDeckReachedFadeOrEnd(
        const DeckAttributes* pDeck, double playPosition, double durationSec) {
    if (!pDeck->isFromDeck) {
        return false;
    }
    if (playPosition >= pDeck->fadeBeginPos || playPosition >= 1.0) {
        return true;
    }
    return durationSec > 0.0 &&
            (1.0 - playPosition) * durationSec <= kMinimumTrackDurationSec;
}
} // anonymous namespace

DeckAttributes::DeckAttributes(int index,
        BaseTrackPlayer* pPlayer)
        : index(index),
          group(pPlayer->getGroup()),
          startPos(kKeepPosition),
          fadeBeginPos(1.0),
          fadeEndPos(1.0),
          isFromDeck(false),
          loading(false),
          m_orientation(group, "orientation"),
          m_playPos(group, "playposition"),
          m_play(group, "play"),
          m_repeat(group, "repeat"),
          m_introStartPos(group, "intro_start_position"),
          m_introEndPos(group, "intro_end_position"),
          m_outroStartPos(group, "outro_start_position"),
          m_outroEndPos(group, "outro_end_position"),
          m_trackSamples(group, "track_samples"),
          m_sampleRate(group, "track_samplerate"),
          m_rateRatio(group, "rate_ratio"),
          m_pPlayer(pPlayer) {
    connect(m_pPlayer, &BaseTrackPlayer::newTrackLoaded, this, &DeckAttributes::slotTrackLoaded);
    connect(m_pPlayer, &BaseTrackPlayer::loadingTrack, this, &DeckAttributes::slotLoadingTrack);
    connect(m_pPlayer, &BaseTrackPlayer::playerEmpty, this, &DeckAttributes::slotPlayerEmpty);
    m_playPos.connectValueChanged(this, &DeckAttributes::slotPlayPosChanged);
    m_play.connectValueChanged(this, &DeckAttributes::slotPlayChanged);
    m_introStartPos.connectValueChanged(this, &DeckAttributes::slotIntroStartPositionChanged);
    m_introEndPos.connectValueChanged(this, &DeckAttributes::slotIntroEndPositionChanged);
    m_outroStartPos.connectValueChanged(this, &DeckAttributes::slotOutroStartPositionChanged);
    m_outroEndPos.connectValueChanged(this, &DeckAttributes::slotOutroEndPositionChanged);
    m_rateRatio.connectValueChanged(this, &DeckAttributes::slotRateChanged);
    m_orientation.connectValueChanged(this, &DeckAttributes::slotOrientationChanged);
}

DeckAttributes::~DeckAttributes() {
}

void DeckAttributes::slotPlayChanged(double v) {
    emit playChanged(this, v > 0.0);
}

void DeckAttributes::slotPlayPosChanged(double v) {
    emit playPositionChanged(this, v);
}

void DeckAttributes::slotIntroStartPositionChanged(double v) {
    emit introStartPositionChanged(this, v);
}

void DeckAttributes::slotIntroEndPositionChanged(double v) {
    emit introEndPositionChanged(this, v);
}

void DeckAttributes::slotOutroStartPositionChanged(double v) {
    emit outroStartPositionChanged(this, v);
}

void DeckAttributes::slotOutroEndPositionChanged(double v) {
    emit outroEndPositionChanged(this, v);
}

void DeckAttributes::slotTrackLoaded(TrackPointer pTrack) {
    disconnect(m_beatsConnection);
    disconnect(m_waveformConnection);
    disconnect(m_vocalsConnection);
    if (pTrack) {
        m_beatsConnection = connect(pTrack.get(),
                &Track::beatsUpdated,
                this,
                &DeckAttributes::slotTrackAnalyzed);
        m_waveformConnection = connect(pTrack.get(),
                &Track::waveformUpdated,
                this,
                &DeckAttributes::slotTrackAnalyzed);
        m_vocalsConnection = connect(pTrack.get(),
                &Track::vocalsUpdated,
                this,
                &DeckAttributes::slotTrackAnalyzed);
    }
    emit trackLoaded(this, pTrack);
}

void DeckAttributes::slotLoadingTrack(TrackPointer pNewTrack, TrackPointer pOldTrack) {
    // qDebug() << "DeckAttributes::slotLoadingTrack";
    emit loadingTrack(this, pNewTrack, pOldTrack);
}

void DeckAttributes::slotPlayerEmpty() {
    emit playerEmpty(this);
}

void DeckAttributes::slotRateChanged(double v) {
    Q_UNUSED(v);
    emit rateChanged(this);
}

void DeckAttributes::slotTrackAnalyzed() {
    emit trackAnalyzed(this);
}

void DeckAttributes::slotOrientationChanged(double v) {
    Q_UNUSED(v);
    emit orientationChanged(this);
}

TrackPointer DeckAttributes::getLoadedTrack() const {
    return m_pPlayer != nullptr ? m_pPlayer->getLoadedTrack() : TrackPointer();
}

AutoDJProcessor::AutoDJProcessor(
        QObject* pParent,
        UserSettingsPointer pConfig,
        PlayerManagerInterface* pPlayerManager,
        TrackCollectionManager* pTrackCollectionManager,
        int iAutoDJPlaylistId)
        : QObject(pParent),
          m_pConfig(pConfig),
          m_pAutoDJTableModel(nullptr),
          m_eState(ADJ_DISABLED),
          m_transitionProgress(0.0),
          m_transitionTime(kTransitionPreferenceDefault),
          m_transitionMode(TransitionMode::DjMix),
          m_crossfaderStartCenter(false),
          m_djMixActive(false),
          m_djMixNow(false),
          m_movingBestMatch(false),
          m_removingFirstTrack(false),
          m_djMixToDeckWasPlaying(false),
          m_pPreparedDeck(nullptr),
          m_pTempoApproachDeck(nullptr),
          m_tempoApproachFromRate(1.0),
          m_pTempoReturnDeck(nullptr),
          m_tempoReturnBegin(0.0),
          m_tempoReturnEnd(0.0),
          m_tempoReturnFromRate(1.0),
          m_pPlayerManager(pPlayerManager),
          m_coCrossfader(QStringLiteral("[Master]"), QStringLiteral("crossfader")),
          m_coCrossfaderReverse(QStringLiteral("[Mixer Profile]"), QStringLiteral("xFaderReverse")),
          m_shufflePlaylist(ConfigKey(kControlGroup, QStringLiteral("shuffle_playlist"))),
          m_skipNext(ConfigKey(kControlGroup, QStringLiteral("skip_next"))),
          m_addRandomTrack(ConfigKey(kControlGroup, QStringLiteral("add_random_track"))),
          m_fadeNow(ConfigKey(kControlGroup, QStringLiteral("fade_now"))),
          m_enabledAutoDJ(ConfigKey(kControlGroup, QStringLiteral("enabled"))) {
    m_pAutoDJTableModel = make_parented<PlaylistTableModel>(
            this, pTrackCollectionManager, "mixxx.db.model.autodj");
    m_pAutoDJTableModel->selectPlaylist(iAutoDJPlaylistId);
    m_pAutoDJTableModel->select();

    connect(&m_shufflePlaylist,
            &ControlPushButton::valueChanged,
            this,
            &AutoDJProcessor::controlShuffle);
    connect(&m_skipNext, &ControlObject::valueChanged, this, &AutoDJProcessor::controlSkipNext);
    connect(&m_addRandomTrack,
            &ControlObject::valueChanged,
            this,
            &AutoDJProcessor::controlAddRandomTrack);
    connect(&m_fadeNow, &ControlObject::valueChanged, this, &AutoDJProcessor::controlFadeNow);
    m_enabledAutoDJ.setButtonMode(mixxx::control::ButtonMode::Toggle);
    m_enabledAutoDJ.connectValueChangeRequest(this,
            &AutoDJProcessor::controlEnableChangeRequest);

    connect(pPlayerManager,
            &PlayerManagerInterface::numberOfDecksChanged,
            this,
            &AutoDJProcessor::slotNumberOfDecksChanged);
    slotNumberOfDecksChanged(pPlayerManager->numberOfDecks());

    QString str_autoDjTransition = m_pConfig->getValueString(
            ConfigKey(kPreferenceGroup, kTransitionPreferenceName));
    if (!str_autoDjTransition.isEmpty()) {
        m_transitionTime = str_autoDjTransition.toDouble();
    }

    m_transitionMode = m_pConfig->getValue(
            ConfigKey(kPreferenceGroup, kTransitionModePreferenceName),
            TransitionMode::DjMix);

    m_fadeWhenAnalyzed.setSingleShot(true);
    m_fadeWhenAnalyzed.setInterval(kMaxAnalysisWaitMillis);
    connect(&m_fadeWhenAnalyzed, &QTimer::timeout, this, [this] {
        fadeNow(true);
    });
}

void AutoDJProcessor::slotNumberOfDecksChanged(int decks) {
    m_decks.reserve(decks);
    // Add more decks if we have not all yet.
    // Mixxx does not support reducing the number of deck
    for (int i = static_cast<int>(m_decks.size()); i < decks; ++i) {
        BaseTrackPlayer* pPlayer = m_pPlayerManager->getDeckBase(i);
        // Shouldn't be possible.
        VERIFY_OR_DEBUG_ASSERT(pPlayer) {
            return;
        }
        m_decks.emplace_back(std::make_unique<DeckAttributes>(i, pPlayer));
    }
}

double AutoDJProcessor::getCrossfader() const {
    if (m_coCrossfaderReverse.toBool()) {
        return m_coCrossfader.get() * -1.0;
    }
    return m_coCrossfader.get();
}

void AutoDJProcessor::setCrossfader(double value) {
    if (m_coCrossfaderReverse.toBool()) {
        value *= -1.0;
    }
    m_coCrossfader.set(value);
}

AutoDJProcessor::AutoDJError AutoDJProcessor::shufflePlaylist(
        const QModelIndexList& selectedIndices) {
    QModelIndex exclude;
    if (m_eState != ADJ_DISABLED) {
        exclude = m_pAutoDJTableModel->index(0, 0);
    }
    m_pAutoDJTableModel->shuffleTracks(selectedIndices, exclude);
    return ADJ_OK;
}

void AutoDJProcessor::fadeNow(bool hurry) {
    if (m_eState != ADJ_IDLE) {
        // we cannot fade if AutoDj is disabled or already fading
        return;
    }

    double crossfader = getCrossfader();
    DeckAttributes* pLeftDeck = getLeftDeck();
    DeckAttributes* pRightDeck = getRightDeck();
    if (!pLeftDeck || !pRightDeck) {
        // User has changed the orientation, disable Auto DJ
        toggleAutoDJ(false);
        emit autoDJError(ADJ_NOT_TWO_DECKS);
        return;
    }

    DeckAttributes* pFromDeck;
    DeckAttributes* pToDeck;

    if (m_transitionMode == TransitionMode::DjMix && crossfader == 0.0) {
        // The crossfader is centered, it doesn't tell which deck is the main one
        crossfader = pRightDeck->isFromDeck ? 1.0 : -1.0;
    }

    if (pLeftDeck->isPlaying() &&
            (!pRightDeck->isPlaying() || crossfader < 0.0)) {
        pFromDeck = pLeftDeck;
        pToDeck = pRightDeck;
    } else if (pRightDeck->isPlaying()) {
        pFromDeck = pRightDeck;
        pToDeck = pLeftDeck;
    } else {
        // Neither deck is playing. Fading now makes no sense.
        return;
    }

    pFromDeck->setRepeat(false);
    pFromDeck->isFromDeck = true;
    pToDeck->isFromDeck = false;

    const double fromDeckEndSecond = getEndSecond(pFromDeck);
    const double toDeckEndSecond = getEndSecond(pToDeck);
    // Since the end position is measured in seconds from 0:00 it is also
    // the track duration. Use this alias for better readability.
    const double fromDeckDuration = fromDeckEndSecond;
    const double toDeckDuration = toDeckEndSecond;
    if (toDeckDuration < kMinimumTrackDurationSec) {
        // Deck is empty or track too short, disable AutoDJ
        // This happens only if the user has changed deck orientation to such deck.
        toggleAutoDJ(false);
        emit autoDJError(ADJ_NOT_TWO_DECKS);
        return;
    }

    if (m_transitionMode == TransitionMode::DjMix) {
        if (pFromDeck->loading || pToDeck->loading) {
            return;
        }
        const TrackPointer pFromTrack = pFromDeck->getLoadedTrack();
        const TrackPointer pToTrack = pToDeck->getLoadedTrack();
        const bool hasBeats = pFromTrack && pToTrack &&
                hasReliableBeats(*pFromTrack) && hasReliableBeats(*pToTrack);
        if (!hasBeats && !hurry) {
            // Mixing right now would only make the beats clash. Start as soon
            // as they are known, see playerTrackAnalyzed()
            if (!m_fadeWhenAnalyzed.isActive()) {
                m_fadeWhenAnalyzed.start();
            }
            return;
        }
        m_fadeWhenAnalyzed.stop();
        // A changing tempo would move the transition again
        m_pTempoReturnDeck = nullptr;
        calculateDjMix(pFromDeck, pToDeck, true, false);
        return;
    }

    // playPosition() is in the range of 0..1
    const double fromDeckCurrentSecond = fromDeckDuration * pFromDeck->playPosition();
    const double toDeckCurrentSecond = toDeckDuration * pToDeck->playPosition();

    if (toDeckDuration - toDeckCurrentSecond < kMinimumTrackDurationSec) {
        // Remaining Track time is too short, user has has seeked near the end
        // Re-cue the track
        pToDeck->setPlayPosition(pToDeck->startPos);
    }

    pFromDeck->fadeBeginPos = fromDeckCurrentSecond;
    // Do not seek to a calculated start point; start the to deck from wherever
    // it is if the user has seeked since loading the track.
    pToDeck->startPos = toDeckCurrentSecond;

    // If the user presses "Fade now", assume they want to fade *now*, not later.
    // So if the spinbox time is negative, do not insert silence.
    double spinboxTime = fabs(m_transitionTime);

    double fadeTime;
    if (m_transitionMode == TransitionMode::FullIntroOutro ||
            m_transitionMode == TransitionMode::FadeAtOutroStart) {
        // Use the intro length as the transition time. If the user has seeked
        // away from the intro start since the track was loaded, start from
        // there and do not seek back to the intro start. If they have seeked
        // past the introEnd or the introEnd is not marked, fall back to the
        // spinbox time.
        double outroEnd = getOutroEndSecond(pFromDeck);
        double introEnd = getIntroEndSecond(pToDeck);
        double introStart = getIntroStartSecond(pToDeck);
        double timeUntilOutroEnd = outroEnd - fromDeckCurrentSecond;

        // IntroStart ends up being equal to introEnd when pToDeck is
        // paused and its introEnd marker is not set. getIntroEndSecond returns
        // introStart thus the two end up having equal values
        if (toDeckCurrentSecond >= introStart &&
                toDeckCurrentSecond <= introEnd &&
                introStart != introEnd) {
            double timeUntilIntroEnd = introEnd - toDeckCurrentSecond;
            // The fade must end by the outro end at the latest.
            fadeTime = math_min(timeUntilIntroEnd, timeUntilOutroEnd);
        } else {
            // If this is true, the fade should have already been started
            // so the user should not have been able to press the Fade button.
            VERIFY_OR_DEBUG_ASSERT(timeUntilOutroEnd > 0) {
                timeUntilOutroEnd = 0;
            }
            fadeTime = math_min(spinboxTime, timeUntilOutroEnd);
        }
    } else {
        fadeTime = spinboxTime;
    }

    fadeTime = math_min(fadeTime, fromDeckEndSecond - fromDeckCurrentSecond);
    fadeTime = math_min(fadeTime,
            (toDeckEndSecond - toDeckCurrentSecond) / 2); // for fade in and out

    pFromDeck->fadeEndPos = fromDeckCurrentSecond + fadeTime;

    // These are expected to be a fraction of the track length.
    pFromDeck->fadeBeginPos /= fromDeckDuration;
    pFromDeck->fadeEndPos /= fromDeckDuration;
    pToDeck->startPos /= toDeckDuration;

    VERIFY_OR_DEBUG_ASSERT(pFromDeck->fadeBeginPos <= 1) {
        pFromDeck->fadeBeginPos = 1;
    }
}

AutoDJProcessor::AutoDJError AutoDJProcessor::skipNext() {
    if (m_eState == ADJ_DISABLED) {
        emit autoDJError(ADJ_IS_INACTIVE);
        return ADJ_IS_INACTIVE;
    }
    // Load the next song from the queue.
    DeckAttributes* pLeftDeck = getLeftDeck();
    DeckAttributes* pRightDeck = getRightDeck();
    if (!pLeftDeck || !pRightDeck) {
        // User has changed the orientation, disable Auto DJ
        toggleAutoDJ(false);
        emit autoDJError(ADJ_NOT_TWO_DECKS);
        return ADJ_NOT_TWO_DECKS;
    }

    if (!pLeftDeck->isPlaying()) {
        removeLoadedTrackFromTopOfQueue(*pLeftDeck);
        loadNextTrackFromQueue(*pLeftDeck);
    } else if (!pRightDeck->isPlaying()) {
        removeLoadedTrackFromTopOfQueue(*pRightDeck);
        loadNextTrackFromQueue(*pRightDeck);
    } else {
        // If both decks are playing remove next track in playlist
        TrackId nextId = m_pAutoDJTableModel->getTrackId(m_pAutoDJTableModel->index(0, 0));
        TrackId leftId = pLeftDeck->getLoadedTrack()->getId();
        TrackId rightId = pRightDeck->getLoadedTrack()->getId();
        if (nextId == leftId || nextId == rightId) {
            // One of the playing tracks is still on top of playlist, remove second item
            m_pAutoDJTableModel->removeTrack(m_pAutoDJTableModel->index(1, 0));
        } else {
            m_pAutoDJTableModel->removeTrack(m_pAutoDJTableModel->index(0, 0));
        }
        maybeFillRandomTracks();
    }
    return ADJ_OK;
}

AutoDJProcessor::AutoDJError AutoDJProcessor::toggleAutoDJ(bool enable) {
    if (enable) { // Enable Auto DJ
        DeckAttributes* pLeftDeck = getLeftDeck();
        DeckAttributes* pRightDeck = getRightDeck();
        if (!pLeftDeck || !pRightDeck) {
            // Keep the current state.
            emitAutoDJStateChanged(m_eState);
            emit autoDJError(ADJ_NOT_TWO_DECKS);
            return ADJ_NOT_TWO_DECKS;
        }

        bool leftDeckPlaying = pLeftDeck->isPlaying();
        bool rightDeckPlaying = pRightDeck->isPlaying();

        if (leftDeckPlaying && rightDeckPlaying) {
            qDebug() << "One deck must be stopped before enabling Auto DJ mode";
            // Keep the current state.
            emitAutoDJStateChanged(m_eState);
            emit autoDJError(ADJ_BOTH_DECKS_PLAYING);
            return ADJ_BOTH_DECKS_PLAYING;
        }
        // Auto-DJ needs at least two decks
        DEBUG_ASSERT(m_decks.size() > 1);

        if (m_transitionMode == TransitionMode::DjMix) {
            djmix::DeckControls::disableVinylControl(pLeftDeck->group);
            djmix::DeckControls::disableVinylControl(pRightDeck->group);
        }

        // TODO: This is a total band aid for making Auto DJ work with four decks.
        // We should design a nicer way to handle this.
        for (const auto& pDeck : m_decks) {
            VERIFY_OR_DEBUG_ASSERT(pDeck) {
                continue;
            }
            if (pDeck.get() == pLeftDeck) {
                continue;
            }
            if (pDeck.get() == pRightDeck) {
                continue;
            }
            if (pDeck->isPlaying()) {
                // Keep the current state.
                emitAutoDJStateChanged(m_eState);
                emit autoDJError(ADJ_UNUSED_DECK_PLAYING);
                return ADJ_UNUSED_DECK_PLAYING;
            }
        }

        if (pLeftDeck->index > 1 || pRightDeck->index > 1) {
            // Left and/or right deck is deck 3/4 which may not be visible.
            // Make sure it is, if the current skin is a 4-deck skin.
            ControlObject::set(
                    ConfigKey(QStringLiteral("[Skin]"), QStringLiteral("show_4decks")), 1);
        }

        // Never load the same track if it is already playing
        if (leftDeckPlaying) {
            removeLoadedTrackFromTopOfQueue(*pLeftDeck);
        } else if (rightDeckPlaying) {
            removeLoadedTrackFromTopOfQueue(*pRightDeck);
        } else {
            // If the first track is already cued at a position in the first
            // 2/3 in on of the Auto DJ decks, start it.
            // If the track is paused at a later position, it is probably too
            // close to the end. In this case it is loaded again at the stored
            // cue point.
            if (pLeftDeck->playPosition() < 0.66 &&
                    removeLoadedTrackFromTopOfQueue(*pLeftDeck)) {
                pLeftDeck->play();
                leftDeckPlaying = true;
            } else if (pRightDeck->playPosition() < 0.66 &&
                    removeLoadedTrackFromTopOfQueue(*pRightDeck)) {
                pRightDeck->play();
                rightDeckPlaying = true;
            }
        }

        if (leftDeckPlaying) {
            moveBestMatchToTopOfQueue(*pRightDeck);
        } else if (rightDeckPlaying) {
            moveBestMatchToTopOfQueue(*pLeftDeck);
        }
        TrackPointer nextTrack = getNextTrackFromQueue();
        if (!nextTrack) {
            qDebug() << "Queue is empty now, disable Auto DJ";
            m_enabledAutoDJ.setAndConfirm(0.0);
            emitAutoDJStateChanged(m_eState);
            emit autoDJError(ADJ_QUEUE_EMPTY);
            return ADJ_QUEUE_EMPTY;
        }

        // Track is available so GO
        m_enabledAutoDJ.setAndConfirm(1.0);
        qDebug() << "Auto DJ enabled";

        m_coCrossfader.connectValueChanged(this, &AutoDJProcessor::crossfaderChanged);

        connect(pLeftDeck,
                &DeckAttributes::playPositionChanged,
                this,
                &AutoDJProcessor::playerPositionChanged);
        connect(pRightDeck,
                &DeckAttributes::playPositionChanged,
                this,
                &AutoDJProcessor::playerPositionChanged);

        connect(pLeftDeck,
                &DeckAttributes::playChanged,
                this,
                &AutoDJProcessor::playerPlayChanged);
        connect(pRightDeck,
                &DeckAttributes::playChanged,
                this,
                &AutoDJProcessor::playerPlayChanged);

        connect(pLeftDeck,
                &DeckAttributes::introStartPositionChanged,
                this,
                &AutoDJProcessor::playerIntroStartChanged);
        connect(pRightDeck,
                &DeckAttributes::introStartPositionChanged,
                this,
                &AutoDJProcessor::playerIntroStartChanged);

        connect(pLeftDeck,
                &DeckAttributes::introEndPositionChanged,
                this,
                &AutoDJProcessor::playerIntroEndChanged);
        connect(pRightDeck,
                &DeckAttributes::introEndPositionChanged,
                this,
                &AutoDJProcessor::playerIntroEndChanged);

        connect(pLeftDeck,
                &DeckAttributes::outroStartPositionChanged,
                this,
                &AutoDJProcessor::playerOutroStartChanged);
        connect(pRightDeck,
                &DeckAttributes::outroStartPositionChanged,
                this,
                &AutoDJProcessor::playerOutroStartChanged);

        connect(pLeftDeck,
                &DeckAttributes::outroEndPositionChanged,
                this,
                &AutoDJProcessor::playerOutroEndChanged);
        connect(pRightDeck,
                &DeckAttributes::outroEndPositionChanged,
                this,
                &AutoDJProcessor::playerOutroEndChanged);

        connect(pLeftDeck,
                &DeckAttributes::trackLoaded,
                this,
                &AutoDJProcessor::playerTrackLoaded);
        connect(pRightDeck,
                &DeckAttributes::trackLoaded,
                this,
                &AutoDJProcessor::playerTrackLoaded);

        connect(pLeftDeck,
                &DeckAttributes::loadingTrack,
                this,
                &AutoDJProcessor::playerLoadingTrack);
        connect(pRightDeck,
                &DeckAttributes::loadingTrack,
                this,
                &AutoDJProcessor::playerLoadingTrack);

        connect(pLeftDeck,
                &DeckAttributes::playerEmpty,
                this,
                &AutoDJProcessor::playerEmpty);
        connect(pRightDeck,
                &DeckAttributes::playerEmpty,
                this,
                &AutoDJProcessor::playerEmpty);

        connect(pLeftDeck,
                &DeckAttributes::rateChanged,
                this,
                &AutoDJProcessor::playerRateChanged);
        connect(pRightDeck,
                &DeckAttributes::rateChanged,
                this,
                &AutoDJProcessor::playerRateChanged);

        connect(pLeftDeck,
                &DeckAttributes::trackAnalyzed,
                this,
                &AutoDJProcessor::playerTrackAnalyzed);
        connect(pRightDeck,
                &DeckAttributes::trackAnalyzed,
                this,
                &AutoDJProcessor::playerTrackAnalyzed);

        connect(pLeftDeck,
                &DeckAttributes::orientationChanged,
                this,
                &AutoDJProcessor::playerOrientationChanged);
        connect(pRightDeck,
                &DeckAttributes::orientationChanged,
                this,
                &AutoDJProcessor::playerOrientationChanged);

        connect(m_pAutoDJTableModel,
                &PlaylistTableModel::firstTrackChanged,
                this,
                &AutoDJProcessor::playlistFirstTrackChanged);

        if (!leftDeckPlaying && !rightDeckPlaying) {
            // Both decks are stopped. Load a track into deck 1 and start it
            // playing. Instruct playerPositionChanged to wait for a
            // playposition update from deck 1. playerPositionChanged for
            // ADJ_ENABLE_P1LOADED will set the crossfader left and remove the
            // loaded track from the queue and wait for the next call to
            // playerPositionChanged for deck1 after the track is loaded.
            m_eState = ADJ_ENABLE_P1LOADED;

            // Move crossfader to the left.
            setCrossfaderToDeck(*pLeftDeck);

            // Load track into the left deck and play. Once it starts playing,
            // we will receive a playerPositionChanged update for deck 1 which
            // will load a track into the right deck and switch to IDLE mode.
            emitLoadTrackToPlayer(nextTrack, pLeftDeck->group, true);
        } else {
            // One of the two decks is playing. Switch into IDLE mode and wait
            // until the playing deck crosses posThreshold to start fading.
            m_eState = ADJ_IDLE;
            if (leftDeckPlaying) {
                // Load track into the right deck.
                emitLoadTrackToPlayer(nextTrack, pRightDeck->group, false);
                // Move crossfader to the left.
                setCrossfaderToDeck(*pLeftDeck);
            } else {
                // Load track into the left deck.
                emitLoadTrackToPlayer(nextTrack, pLeftDeck->group, false);
                // Move crossfader to the right.
                setCrossfaderToDeck(*pRightDeck);
            }
        }
        emitAutoDJStateChanged(m_eState);
    } else { // Disable Auto DJ
        m_enabledAutoDJ.setAndConfirm(0.0);
        qDebug() << "Auto DJ disabled";
        m_eState = ADJ_DISABLED;
        m_fadeWhenAnalyzed.stop();
        m_djMixNow = false;
        m_analyzedAhead.clear();
        m_upcomingTracks.clear();
        disconnect(&m_coCrossfader,
                &ControlProxy::valueChanged,
                this,
                &AutoDJProcessor::crossfaderChanged);
        disconnect(m_pAutoDJTableModel,
                &PlaylistTableModel::firstTrackChanged,
                this,
                &AutoDJProcessor::playlistFirstTrackChanged);
        for (const auto& pDeck : m_decks) {
            pDeck->disconnect(this);
        }
        releaseDjMix();
        if (m_pConfig->getValue<bool>(ConfigKey(kPreferenceGroup,
                    QStringLiteral("center_xfader_when_disabling")))) {
            m_coCrossfader.set(0);
        }
        emitAutoDJStateChanged(m_eState);
    }
    return ADJ_OK;
}

void AutoDJProcessor::controlEnableChangeRequest(double value) {
    toggleAutoDJ(value > 0.0);
}

void AutoDJProcessor::controlFadeNow(double value) {
    if (value > 0.0) {
        fadeNow();
    }
}

void AutoDJProcessor::controlShuffle(double value) {
    if (value > 0.0) {
        shufflePlaylist(QModelIndexList());
    }
}

void AutoDJProcessor::controlSkipNext(double value) {
    if (value > 0.0) {
        skipNext();
    }
}

void AutoDJProcessor::controlAddRandomTrack(double value) {
    if (value > 0.0) {
        emit randomTrackRequested(1);
    }
}

void AutoDJProcessor::crossfaderChanged(double value) {
    if (m_eState == ADJ_IDLE) {
        // The user is changing the crossfader manually. If the user has
        // moved it all the way to the other side, make the deck faded away
        // from the new "to deck" by loading the next track into it.
        DeckAttributes* pFromDeck = getFromDeck();
        VERIFY_OR_DEBUG_ASSERT(pFromDeck) {
            // we have always a from deck in case of state IDLE
            return;
        }

        DeckAttributes* pToDeck = getOtherDeck(pFromDeck);
        if (!pToDeck) {
            // we have always a from deck in case of state IDLE
            // if the user has not changed the deck orientation
            return;
        }

        double crossfaderPosition = value * (m_coCrossfaderReverse.toBool() ? -1 : 1);
        if ((crossfaderPosition == 1.0 && pFromDeck->isLeft()) ||       // crossfader right
                (crossfaderPosition == -1.0 && pFromDeck->isRight())) { // crossfader left
            if (kLogger.debugEnabled()) {
                kLogger.debug() << "crossfaderChanged force-advance"
                                << "from" << pFromDeck->group
                                << "to" << pToDeck->group
                                << "xfader" << crossfaderPosition;
            }
            if (!pToDeck->isPlaying()) {
                if (getEndSecond(pToDeck) >= kMinimumTrackDurationSec) {
                    // Re-cue the track if the user has seeked it to the very end
                    if (pToDeck->playPosition() >= pToDeck->fadeBeginPos) {
                        pToDeck->setPlayPosition(pToDeck->startPos);
                    }
                    pToDeck->play();
                } else {
                    // Track in toDeck was ejected manually, stop.
                    toggleAutoDJ(false);
                    return;
                }
            }
            pFromDeck->stop();

            // Now that we have started the other deck playing, remove the track
            // that was "on deck" from the top of the queue.
            removeLoadedTrackFromTopOfQueue(*pToDeck);
            loadNextTrackFromQueue(*pFromDeck);
        }
    }
}

void AutoDJProcessor::playerPositionChanged(DeckAttributes* pAttributes,
        double thisPlayPosition) {
    // qDebug() << "player" << pAttributes->group << "PositionChanged(" << value << ")";
    if (m_eState == ADJ_DISABLED) {
        // nothing to do
        return;
    }

    DeckAttributes* thisDeck = pAttributes;
    DeckAttributes* otherDeck = getOtherDeck(thisDeck);
    if (!otherDeck) {
        // This happens if this deck has no orientation or
        // there is no deck with the opposite orientation
        return;
    }

    // Note: this can be a delayed call of playerPositionChanged() where
    // the track was playing, but is now stopped.
    bool thisDeckPlaying = thisDeck->isPlaying();
    bool otherDeckPlaying = otherDeck->isPlaying();

    // To switch out of ADJ_ENABLE_P1LOADED we wait for a playposition update
    // for either deck.
    if (m_eState == ADJ_ENABLE_P1LOADED) {
        DeckAttributes* leftDeck;
        DeckAttributes* rightDeck;

        if (thisDeck->isLeft()) {
            leftDeck = thisDeck;
            DEBUG_ASSERT(otherDeck->isRight());
            rightDeck = otherDeck;
        } else {
            DEBUG_ASSERT(thisDeck->isRight());
            rightDeck = thisDeck;
            DEBUG_ASSERT(otherDeck->isLeft());
            leftDeck = otherDeck;
        }

        // Note: If a playing deck has reached the end the play state is already reset
        bool leftDeckPlaying = leftDeck->isPlaying();
        bool rightDeckPlaying = rightDeck->isPlaying();
        bool leftDeckReachesEnd = thisDeck->isLeft() && thisPlayPosition >= 1.0;

        if (leftDeckPlaying || rightDeckPlaying || leftDeckReachesEnd) {
            // One of left and right is playing. Switch to IDLE mode and make
            // sure our thresholds are configured (by calling calculateTransition
            // for the playing deck).
            m_eState = ADJ_IDLE;

            if (!rightDeckPlaying) {
                // Only left deck playing!
                // In ADJ_ENABLE_P1LOADED mode we wait until the left deck
                // successfully starts playing. We don't know in toggleAutoDJ
                // whether the track will load successfully so we have to
                // wait. If the track fails to load then playerTrackLoadFailed
                // will remove it from the top of the queue and request another
                // track. Remove the left deck's current track from the queue
                // since it is the track we requested in toggleAutoDJ.
                removeLoadedTrackFromTopOfQueue(*leftDeck);

                // Load the next track into the right player since it is not
                // playing.
                loadNextTrackFromQueue(*rightDeck);

                // Note: calculateTransition() is called in playerTrackLoaded()
            } else {
                // At least right deck is playing
                // Set crossfade thresholds for right deck.
                if (kLogger.debugEnabled()) {
                    kLogger.debug() << "playerPositionChanged"
                                    << "right deck playing";
                }
                calculateTransition(rightDeck, leftDeck, false);
            }
            emitAutoDJStateChanged(m_eState);
        }
        return;
    }

    // In FADING states, we expect that both tracks are playing.
    // Normally the the fading fromDeck stops after the transition is over and
    // we need to replace it with a new track from the queue.
    if (m_eState == ADJ_LEFT_FADING || m_eState == ADJ_RIGHT_FADING) {
        // Once P1 or P2 has stopped switch out of fading mode to idle.
        // If the user stops the toDeck during a fade, let the fade continue
        // and do not load the next track.
        if (!otherDeckPlaying && otherDeck->isFromDeck) {
            // Force crossfader all the way to the (non fading) toDeck.
            setCrossfaderToDeck(*thisDeck);
            if (m_djMixActive) {
                finishDjMix(otherDeck, thisDeck);
            }
            if (kLogger.debugEnabled()) {
                kLogger.debug() << "playerPositionChanged" << thisDeck->group
                                << "fade complete" << autoDJStateName(m_eState)
                                << "-> IDLE";
            }
            m_eState = ADJ_IDLE;
            // Invalidate threshold calculated for the old otherDeck
            // This avoids starting a fade back before the new track is
            // loaded into the otherDeck
            thisDeck->fadeBeginPos = 1.0;
            thisDeck->fadeEndPos = 1.0;
            otherDeck->isFromDeck = false;
            // Load the next track to otherDeck.
            loadNextTrackFromQueue(*otherDeck);
            emitAutoDJStateChanged(m_eState);
            return;
        }
    }

    if (!m_djMixActive && otherDeck->pMixControls && !otherDeckPlaying &&
            otherDeck != m_pPreparedDeck) {
        // The outgoing track of the last DJ mix is silent by now, its faders
        // can be moved without being heard.
        otherDeck->pMixControls->restoreLevels();
        otherDeck->pMixControls->restoreRateRatio();
        otherDeck->pMixControls.reset();
    }
    if (thisDeckPlaying) {
        updateTempoReturn(thisDeck, thisPlayPosition);
        updateTempoApproach(thisDeck, thisPlayPosition);
    }

    const bool fromDeckAtFadeOrEnd = fromDeckReachedFadeOrEnd(
            thisDeck, thisPlayPosition, getEndSecond(thisDeck));

    if (m_eState == ADJ_IDLE) {
        if (!thisDeckPlaying && thisPlayPosition < 1) {
            // this is a cueing seek, recalculate the transition, from the
            // new position.
            // This can be our own seek to startPos or a random seek by a user.
            // we need to call calculateTransition() because we are not sure.
            // If using the full track mode with a transition time of 0,
            // thisDeckPlaying will be false but the transition should not be
            // recalculated here.
            // Don't adjust transition when reaching the end. In this case it is
            // always stopped. The engine may also stop play before playposition
            // reaches 1.0, so treat a from-deck stopped near EOF as the fade
            // point rather than a cueing seek (which would swap from/to roles).
            if (fromDeckAtFadeOrEnd) {
                if (kLogger.debugEnabled()) {
                    kLogger.debug() << "playerPositionChanged" << thisDeck->group
                                    << "from-deck stopped at EOF, start transition"
                                    << "pos" << thisPlayPosition
                                    << "fadeBegin" << thisDeck->fadeBeginPos;
                }
            } else {
                if (kLogger.debugEnabled()) {
                    kLogger.debug() << "playerPositionChanged" << thisDeck->group
                                    << "cueing seek" << thisPlayPosition;
                }
                calculateTransition(otherDeck, thisDeck, false);
            }
        } else if (thisDeck->isRepeat()) {
            // repeat pauses auto DJ
            return;
        }
    }

    // If we are past this deck's posThreshold then:
    // - transition into fading mode, play the other deck and fade to it.
    // - check if fading is done and stop the deck
    // - update the crossfader
    if (thisDeck->isFromDeck && !otherDeck->loading &&
            (thisPlayPosition >= thisDeck->fadeBeginPos ||
                    (!thisDeckPlaying && fromDeckAtFadeOrEnd))) {
        if (m_eState == ADJ_IDLE) {
            if (m_transitionMode == TransitionMode::DjMix && thisDeckPlaying &&
                    !otherDeckPlaying &&
                    (thisPlayPosition - thisDeck->fadeBeginPos) *
                                    getEndSecond(thisDeck) >
                            kMaxLateSeconds) {
                // The user has skipped the begin of the transition. Starting
                // anywhere in a bar would mess up the beats of both tracks,
                // find a new place with the time left.
                recalculateDjMix(thisDeck, otherDeck);
                if (thisPlayPosition < thisDeck->fadeBeginPos) {
                    return;
                }
            }
            if (thisDeckPlaying || thisPlayPosition >= 1.0 || fromDeckAtFadeOrEnd) {
                // Set the state as FADING.
                m_eState = thisDeck->isLeft() ? ADJ_LEFT_FADING : ADJ_RIGHT_FADING;
                if (kLogger.debugEnabled()) {
                    kLogger.debug() << "playerPositionChanged" << thisDeck->group
                                    << "start fade" << autoDJStateName(m_eState)
                                    << "pos" << thisPlayPosition
                                    << "fadeBegin" << thisDeck->fadeBeginPos
                                    << "fadeEnd" << thisDeck->fadeEndPos
                                    << "playing" << thisDeckPlaying;
                }
                m_transitionProgress = 0.0;
                emitAutoDJStateChanged(m_eState);

                if (m_transitionMode == TransitionMode::DjMix) {
                    startDjMix(thisDeck, otherDeck);
                    // Note: This is a DB call and takes long.
                    removeLoadedTrackFromTopOfQueue(*otherDeck);
                    return;
                }

                const double toDeckFadeDistance =
                        (thisDeck->fadeEndPos - thisDeck->fadeBeginPos) *
                        getEndSecond(thisDeck) / getEndSecond(otherDeck);
                // Re-cue the track if the user has seeked forward and will miss the fadeBeginPos
                if (otherDeck->playPosition() >= otherDeck->fadeBeginPos - toDeckFadeDistance) {
                    otherDeck->setPlayPosition(otherDeck->startPos);
                }

                if (m_crossfaderStartCenter) {
                    setCrossfader(0.0);
                } else if (thisDeck->fadeBeginPos >= thisDeck->fadeEndPos) {
                    setCrossfader(thisDeck->isLeft() ? 1.0 : -1.0);
                }

                if (!otherDeckPlaying) {
                    otherDeck->play();
                }

                // Now that we have started the other deck playing, remove the track
                // that was "on deck" from the top of the queue.
                // Note: This is a DB call and takes long.
                removeLoadedTrackFromTopOfQueue(*otherDeck);
            } else {
                if (kLogger.debugEnabled()) {
                    kLogger.debug() << "playerPositionChanged"
                                    << pAttributes->group << thisPlayPosition
                                    << "but not playing";
                }
            }
        }

        if (m_djMixActive) {
            updateDjMix(thisDeck, otherDeck, thisPlayPosition);
            return;
        }

        double crossfaderTarget;
        if (m_eState == ADJ_LEFT_FADING) {
            crossfaderTarget = 1.0;

        } else if (m_eState == ADJ_RIGHT_FADING) {
            crossfaderTarget = -1.0;
        } else {
            // this happens if the not playing track is cued into the outro region,
            // calculated for the swapped roles.
            return;
        }

        double currentCrossfader = getCrossfader();

        if (currentCrossfader == crossfaderTarget) {
            // We are done, the fading (from) track is silenced.
            // We don't handle mode switches here since that's handled by
            // the next playerPositionChanged call otherDeck (see the
            // P1/P2FADING case above).
            thisDeck->stop();
            m_transitionProgress = 1.0;
            // Note: If the user has stopped the toDeck during the transition.
            // this deck just stops as well. In this case a stopped AutoDJ is accepted
            // because the use did it intentionally
        } else {
            // We are in Fading state.
            // Calculate the current transitionProgress, the place between begin
            // and end position and the step we have taken since the last call
            double transitionProgress = (thisPlayPosition - thisDeck->fadeBeginPos) /
                    (thisDeck->fadeEndPos - thisDeck->fadeBeginPos);
            double transitionStep = transitionProgress - m_transitionProgress;
            if (transitionStep > 0.0) {
                // We have made progress.
                // Backward seeks pause the transitions; forward seeks speed up
                // the transitions. If there has been a seek beyond endPos, end
                // the transition immediately.
                double remainingCrossfader = crossfaderTarget - currentCrossfader;
                double adjustment = remainingCrossfader /
                        (1.0 - m_transitionProgress) * transitionStep;
                // we move the crossfader linearly with
                // movements in this track's play position.
                setCrossfader(currentCrossfader + adjustment);
            }
            m_transitionProgress = transitionProgress;
            // if we are at 1.0 here, we need an additional callback until the last
            // step is processed and we can stop the deck.
        }
    } else if (kLogger.debugEnabled() &&
            (thisPlayPosition >= thisDeck->fadeBeginPos || fromDeckAtFadeOrEnd)) {
        kLogger.debug() << "playerPositionChanged skip fade" << thisDeck->group
                        << "pos" << thisPlayPosition
                        << "fadeBegin" << thisDeck->fadeBeginPos
                        << "isFromDeck" << thisDeck->isFromDeck
                        << "otherLoading" << otherDeck->loading
                        << "playing" << thisDeckPlaying
                        << "state" << autoDJStateName(m_eState);
    }
}

TrackPointer AutoDJProcessor::getNextTrackFromQueue() {
    // Get the track at the top of the playlist.
    bool randomQueueEnabled = m_pConfig->getValue<bool>(
            ConfigKey(kPreferenceGroup, QStringLiteral("EnableRandomQueue")));
    int minAutoDJCrateTracks =
            m_pConfig->getValueString(ConfigKey(kPreferenceGroup,
                                              QStringLiteral("RandomQueueMinimumAllowed")))
                    .toInt();
    int tracksToAdd = minAutoDJCrateTracks - m_pAutoDJTableModel->rowCount();
    // In case we start off with < minimum tracks
    if (randomQueueEnabled && (tracksToAdd > 0)) {
        emit randomTrackRequested(tracksToAdd);
    }

    while (true) {
        TrackPointer pNextTrack = m_pAutoDJTableModel->getTrack(
                m_pAutoDJTableModel->index(0, 0));

        if (pNextTrack) {
            if (pNextTrack->getFileInfo().checkFileExists()) {
                return pNextTrack;
            } else {
                // Remove missing track from auto DJ playlist.
                qWarning() << "Auto DJ: Skip missing track" << pNextTrack->getLocation();
                m_pAutoDJTableModel->removeTrack(
                        m_pAutoDJTableModel->index(0, 0));
                // Don't "Requeue" missing tracks to avoid andless loops
                maybeFillRandomTracks();
            }
        } else {
            // We're out of tracks. Return the null TrackPointer.
            return pNextTrack;
        }
    }
}

int AutoDJProcessor::findBestMatchInQueue(
        const Match& previous, const QSet<int>& excludedRows) const {
    int bestRow = -1;
    double bestCost = 0;
    const int count = std::min(kMaxMatchedTracks, m_pAutoDJTableModel->rowCount());
    for (int row = 0; row < count; ++row) {
        if (excludedRows.contains(row)) {
            continue;
        }
        const Match next = matchInQueue(row);
        const double cost = djmix::matchCost(previous.bpm, previous.key, next.bpm, next.key) +
                // The order of the user counts if tracks fit equally well
                kMatchCostPerRow * row;
        if (bestRow < 0 || cost < bestCost) {
            bestRow = row;
            bestCost = cost;
        }
    }
    return bestRow;
}

AutoDJProcessor::Match AutoDJProcessor::matchInQueue(int row) const {
    // Qt::DisplayRole would return texts for the current locale
    const auto value = [this, row](ColumnCache::Column column) {
        return m_pAutoDJTableModel
                ->index(row, m_pAutoDJTableModel->fieldIndex(column))
                .data(Qt::EditRole);
    };
    Match match;
    match.bpm = mixxx::Bpm(value(ColumnCache::COLUMN_LIBRARYTABLE_BPM).toDouble());
    match.key = KeyUtils::keyFromNumericValue(
            value(ColumnCache::COLUMN_LIBRARYTABLE_KEY_ID).toInt());
    return match;
}

bool AutoDJProcessor::isSmartOrderEnabled() const {
    return m_transitionMode == TransitionMode::DjMix &&
            m_pConfig->getValue(
                    ConfigKey(kPreferenceGroup, QStringLiteral("SmartOrder")), true);
}

void AutoDJProcessor::moveBestMatchToTopOfQueue(const DeckAttributes& deck) {
    if (!isSmartOrderEnabled()) {
        return;
    }
    if (m_firstTrackOfUser.isValid() &&
            m_pAutoDJTableModel->getTrackId(m_pAutoDJTableModel->index(0, 0)) ==
                    m_firstTrackOfUser) {
        return;
    }
    const DeckAttributes* pOtherDeck = getOtherDeck(&deck);
    const TrackPointer pPrevious = pOtherDeck ? pOtherDeck->getLoadedTrack() : TrackPointer();
    if (!pPrevious || !pOtherDeck->isPlaying()) {
        return;
    }
    const int row = findBestMatchInQueue(
            Match{mixxx::Bpm(pPrevious->getBpm()), pPrevious->getKey()}, {});
    if (row <= 0) {
        return;
    }
    m_movingBestMatch = true;
    m_pAutoDJTableModel->moveTrack(m_pAutoDJTableModel->index(row, 0),
            m_pAutoDJTableModel->index(0, 0));
    m_movingBestMatch = false;
}

bool AutoDJProcessor::loadNextTrackFromQueue(
        const DeckAttributes& deck, bool play) {
    if (!play) {
        moveBestMatchToTopOfQueue(deck);
    }
    TrackPointer nextTrack = getNextTrackFromQueue();

    // We ran out of tracks in the queue.
    if (!nextTrack) {
        // Disable AutoDJ.
        toggleAutoDJ(false);

        // And eject track (nextTrack is null) as "End of auto DJ warning"
        emitLoadTrackToPlayer(nextTrack, deck.group, false);
        return false;
    }

    emitLoadTrackToPlayer(nextTrack, deck.group, play);
    return true;
}

bool AutoDJProcessor::removeLoadedTrackFromTopOfQueue(const DeckAttributes& deck) {
    return removeTrackFromTopOfQueue(deck.getLoadedTrack());
}

bool AutoDJProcessor::removeTrackFromTopOfQueue(TrackPointer pTrack) {
    // No track to test for.
    if (!pTrack) {
        return false;
    }

    TrackId trackId(pTrack->getId());

    // Loaded track is not a library track.
    if (!trackId.isValid()) {
        return false;
    }

    // Get the track id at the top of the playlist.
    TrackId nextId(m_pAutoDJTableModel->getTrackId(
            m_pAutoDJTableModel->index(0, 0)));

    // No track at the top of the queue.
    if (!nextId.isValid()) {
        return false;
    }

    // If the loaded track is not the next track in the queue then do nothing.
    if (trackId != nextId) {
        return false;
    }

    // Remove the top track.
    m_removingFirstTrack = true;
    m_pAutoDJTableModel->removeTrack(m_pAutoDJTableModel->index(0, 0));
    m_removingFirstTrack = false;

    // Re-queue if configured.
    if (m_pConfig->getValueString(ConfigKey(kPreferenceGroup, QStringLiteral("Requeue"))).toInt()) {
        m_pAutoDJTableModel->appendTrack(nextId);
    }

    maybeFillRandomTracks();
    return true;
}

void AutoDJProcessor::maybeFillRandomTracks() {
    int minAutoDJCrateTracks =
            m_pConfig->getValueString(ConfigKey(kPreferenceGroup,
                                              QStringLiteral("RandomQueueMinimumAllowed")))
                    .toInt();
    bool randomQueueEnabled =
            m_pConfig->getValueString(
                             ConfigKey(kPreferenceGroup,
                                     QStringLiteral("EnableRandomQueue")))
                    .toInt() == 1;

    int tracksToAdd = minAutoDJCrateTracks - m_pAutoDJTableModel->rowCount();
    if (randomQueueEnabled && (tracksToAdd > 0)) {
        qDebug() << "Randomly adding tracks";
        emit randomTrackRequested(tracksToAdd);
    }
}

void AutoDJProcessor::playerPlayChanged(DeckAttributes* thisDeck, bool playing) {
    if (kLogger.debugEnabled()) {
        kLogger.debug() << "playerPlayChanged" << thisDeck->group << playing;
    }

    if (m_eState != ADJ_IDLE) {
        // We don't want to recalculate a running transition
        return;
    }

    if (thisDeck->loading) {
        // Note: When loading a new deck this signal arrives before the
        // playerTrackLoaded();
        return;
    }

    DeckAttributes* otherDeck = getOtherDeck(thisDeck);
    if (!otherDeck) {
        // This happens if all decks have center orientation
        return;
    }

    if (playing) {
        if (!otherDeck->isPlaying()) {
            // In case both decks were stopped and now this one just started, make
            // this deck the "from deck".
            calculateTransition(thisDeck, getOtherDeck(thisDeck), false);
        }
    } else {
        // Deck paused
        if (fromDeckReachedFadeOrEnd(
                    thisDeck, thisDeck->playPosition(), getEndSecond(thisDeck))) {
            // Engine may stop play at EOF before playposition reaches fadeBeginPos
            // or 1.0. Start the same IDLE->FADING path used when position crosses
            // the threshold. Pass at least fadeBeginPos so the fade gate matches.
            if (kLogger.debugEnabled()) {
                kLogger.debug() << "playerPlayChanged" << thisDeck->group
                                << "from-deck stopped at fade/EOF, start transition"
                                << "pos" << thisDeck->playPosition()
                                << "fadeBegin" << thisDeck->fadeBeginPos;
            }
            playerPositionChanged(thisDeck,
                    math_max(thisDeck->playPosition(), thisDeck->fadeBeginPos));
            return;
        }
        // This may happen if the user has previously pressed play on the "to deck"
        // before fading, for example to adjust the intro/outro cues, and lets the
        // deck play until the end, seek back to the start point instead of keeping
        if (thisDeck->playPosition() >= 1.0 && !thisDeck->isFromDeck) {
            // toDeck has stopped at the end. Recalculate the transition, because
            // it has been done from a now irrelevant previous position.
            // This forces the other deck to be the fromDeck.
            thisDeck->startPos = kKeepPosition;
            calculateTransition(otherDeck, thisDeck, true);
            if (thisDeck->startPos != kKeepPosition) {
                // Note: this seek will trigger the playerPositionChanged slot
                // which may calls the calculateTransition() again without seek = true;
                thisDeck->setPlayPosition(thisDeck->startPos);
            }
        }
    }
}

void AutoDJProcessor::playerIntroStartChanged(DeckAttributes* pAttributes, double position) {
    if (kLogger.debugEnabled()) {
        kLogger.debug() << "playerIntroStartChanged" << pAttributes->group << position;
    }
    // nothing to do, because we want not to re-cue the toDeck and the from
    // Deck has already passed the intro
}

void AutoDJProcessor::playerIntroEndChanged(DeckAttributes* pAttributes, double position) {
    if (kLogger.debugEnabled()) {
        kLogger.debug() << "playerIntroEndChanged" << pAttributes->group << position;
    }

    if (m_eState != ADJ_IDLE) {
        // We don't want to recalculate a running transition
        return;
    }

    if (pAttributes->isFromDeck) {
        // We have already passed the intro
        return;
    }
    DeckAttributes* fromDeck = getFromDeck();
    if (!fromDeck) {
        return;
    }
    calculateTransition(fromDeck, getOtherDeck(fromDeck), false);
}

void AutoDJProcessor::playerOutroStartChanged(DeckAttributes* pAttributes, double position) {
    if (kLogger.debugEnabled()) {
        kLogger.debug() << "playerOutroStartChanged" << pAttributes->group << position;
    }

    if (m_eState != ADJ_IDLE) {
        // We don't want to recalculate a running transition
        return;
    }

    DeckAttributes* fromDeck = getFromDeck();
    if (!fromDeck) {
        return;
    }
    calculateTransition(fromDeck, getOtherDeck(fromDeck), false);
}

void AutoDJProcessor::playerOutroEndChanged(DeckAttributes* pAttributes, double position) {
    if (kLogger.debugEnabled()) {
        kLogger.debug() << "playerOutroEndChanged" << pAttributes->group << position;
    }

    if (m_eState != ADJ_IDLE) {
        // We don't want to recalculate a running transition
        return;
    }

    DeckAttributes* fromDeck = getFromDeck();
    if (!fromDeck) {
        return;
    }
    calculateTransition(fromDeck, getOtherDeck(fromDeck), false);
}

double AutoDJProcessor::getIntroStartSecond(DeckAttributes* pDeck) {
    const mixxx::audio::FramePos trackEndPosition = pDeck->trackEndPosition();
    const mixxx::audio::FramePos introStartPosition = pDeck->introStartPosition();
    const mixxx::audio::FramePos introEndPosition = pDeck->introEndPosition();
    if (!introStartPosition.isValid() || introStartPosition > trackEndPosition) {
        double firstSoundSecond = getFirstSoundSecond(pDeck);
        if (!introEndPosition.isValid() || introEndPosition > trackEndPosition) {
            // No intro start and intro end set, use First Sound.
            return firstSoundSecond;
        }
        double introEndSecond = framePositionToSeconds(introEndPosition, pDeck);
        if (m_transitionTime >= 0) {
            return introEndSecond - m_transitionTime;
        }
        return introEndSecond;
    }
    return framePositionToSeconds(introStartPosition, pDeck);
}

double AutoDJProcessor::getIntroEndSecond(DeckAttributes* pDeck) {
    const mixxx::audio::FramePos trackEndPosition = pDeck->trackEndPosition();
    const mixxx::audio::FramePos introEndPosition = pDeck->introEndPosition();
    if (!introEndPosition.isValid() || introEndPosition > trackEndPosition) {
        // Assume a zero length intro if introEnd is not set.
        // The introStart is automatically placed by AnalyzerSilence, so use
        // that as a fallback if the user has not placed outroStart. If it has
        // not been placed, getIntroStartPosition will return 0:00.
        return getIntroStartSecond(pDeck);
    }
    return framePositionToSeconds(introEndPosition, pDeck);
}

double AutoDJProcessor::getOutroStartSecond(DeckAttributes* pDeck) {
    const mixxx::audio::FramePos trackEndPosition = pDeck->trackEndPosition();
    const mixxx::audio::FramePos outroStartPosition = pDeck->outroStartPosition();
    if (!outroStartPosition.isValid() || outroStartPosition > trackEndPosition) {
        // Assume a zero length outro if outroStart is not set.
        // The outroEnd is automatically placed by AnalyzerSilence, so use
        // that as a fallback if the user has not placed outroStart. If it has
        // not been placed, getOutroEndPosition will return the end of the track.
        return getOutroEndSecond(pDeck);
    }
    return framePositionToSeconds(outroStartPosition, pDeck);
}

double AutoDJProcessor::getOutroEndSecond(DeckAttributes* pDeck) {
    const mixxx::audio::FramePos trackEndPosition = pDeck->trackEndPosition();
    const mixxx::audio::FramePos outroStartPosition = pDeck->outroStartPosition();
    const mixxx::audio::FramePos outroEndPosition = pDeck->outroEndPosition();
    if (!outroEndPosition.isValid() || outroEndPosition > trackEndPosition) {
        double lastSoundSecond = getLastSoundSecond(pDeck);
        DEBUG_ASSERT(lastSoundSecond <= framePositionToSeconds(trackEndPosition, pDeck));
        if (!outroStartPosition.isValid() || outroStartPosition > trackEndPosition) {
            // No outro start and outro end set, use Last Sound.
            return lastSoundSecond;
        }
        // Try to find a better Outro End using Outro Start and transition time
        double outroStartSecond = framePositionToSeconds(outroStartPosition, pDeck);
        if (m_transitionTime >= 0 && lastSoundSecond > outroStartSecond) {
            double outroEndFromTime = outroStartSecond + m_transitionTime;
            if (outroEndFromTime < lastSoundSecond) {
                // The outroEnd is automatically placed by AnalyzerSilence at the last sound
                // Here the user has removed it, but has placed a outro start.
                // Use the transition time instead of the dismissed last sound position.
                return outroEndFromTime;
            }
            return lastSoundSecond;
        }
        return outroStartSecond;
    }
    return framePositionToSeconds(outroEndPosition, pDeck);
}

double AutoDJProcessor::getFirstSoundSecond(DeckAttributes* pDeck) {
    TrackPointer pTrack = pDeck->getLoadedTrack();
    if (!pTrack) {
        return 0.0;
    }

    CuePointer pFromTrackN60dBSound = pTrack->findCueByType(mixxx::CueType::N60dBSound);
    if (pFromTrackN60dBSound) {
        const mixxx::audio::FramePos firstSound = pFromTrackN60dBSound->getPosition();
        if (firstSound.isValid()) {
            const mixxx::audio::FramePos trackEndPosition = pDeck->trackEndPosition();
            if (firstSound <= trackEndPosition) {
                return framePositionToSeconds(firstSound, pDeck);
            } else {
                qWarning() << "-60 dB Sound Cue starts after track end in:"
                           << pTrack->getLocation()
                           << "Using the first sample instead.";
            }
        }
    }
    return 0.0;
}

double AutoDJProcessor::getLastSoundSecond(DeckAttributes* pDeck) {
    TrackPointer pTrack = pDeck->getLoadedTrack();
    if (!pTrack) {
        return 0.0;
    }

    const mixxx::audio::FramePos trackEndPosition = pDeck->trackEndPosition();
    CuePointer pFromTrackN60dBSound = pTrack->findCueByType(mixxx::CueType::N60dBSound);
    if (pFromTrackN60dBSound && pFromTrackN60dBSound->getLengthFrames() > 0.0) {
        const mixxx::audio::FramePos lastSound = pFromTrackN60dBSound->getEndPosition();
        if (lastSound > mixxx::audio::FramePos(0.0)) {
            if (lastSound <= trackEndPosition) {
                return framePositionToSeconds(lastSound, pDeck);
            } else {
                qWarning() << "-60 dB Sound Cue ends after track end in:"
                           << pTrack->getLocation()
                           << "Using the last sample instead.";
            }
        }
    }
    return framePositionToSeconds(trackEndPosition, pDeck);
}

double AutoDJProcessor::getEndSecond(DeckAttributes* pDeck) {
    TrackPointer pTrack = pDeck->getLoadedTrack();
    if (!pTrack) {
        return 0.0;
    }

    mixxx::audio::FramePos trackEndPosition = pDeck->trackEndPosition();
    return framePositionToSeconds(trackEndPosition, pDeck);
}

double AutoDJProcessor::framePositionToSeconds(
        mixxx::audio::FramePos position, DeckAttributes* pDeck) {
    mixxx::audio::SampleRate sampleRate = pDeck->sampleRate();
    if (!sampleRate.isValid() || !position.isValid()) {
        return 0.0;
    }

    return position.value() / sampleRate / pDeck->rateRatio();
}

void AutoDJProcessor::calculateTransition(DeckAttributes* pFromDeck,
        DeckAttributes* pToDeck,
        bool seekToStartPoint) {
    VERIFY_OR_DEBUG_ASSERT(pFromDeck && pToDeck) {
        return;
    }
    if (pFromDeck->loading || pToDeck->loading) {
        // don't use halve new halve old data during
        // changing of tracks
        return;
    }

    // We require ADJ_IDLE to prevent changing the thresholds in the middle of a
    // fade.
    VERIFY_OR_DEBUG_ASSERT(m_eState == ADJ_IDLE) {
        return;
    }

    const double fromDeckEndPosition = getEndSecond(pFromDeck);
    const double toDeckEndPosition = getEndSecond(pToDeck);
    // Since the end position is measured in seconds from 0:00 it is also
    // the track duration. Use this alias for better readability.
    const double fromDeckDuration = fromDeckEndPosition;
    const double toDeckDuration = toDeckEndPosition;

    VERIFY_OR_DEBUG_ASSERT(fromDeckDuration >= kMinimumTrackDurationSec) {
        // Track has no duration or too short. This should not happen, because short
        // tracks are skipped after load. Play ToDeck immediately.
        pFromDeck->fadeBeginPos = 0;
        pFromDeck->fadeEndPos = 0;
        pToDeck->startPos = kKeepPosition;
        return;
    }
    if (toDeckDuration == 0) {
        // This is a seek call to zero after ejecting the track
        // this signal is received before the track pointer becomes null
        return;
    }
    VERIFY_OR_DEBUG_ASSERT(toDeckDuration >= kMinimumTrackDurationSec) {
        // Track has no duration or too short. This should not happen, because short
        // tracks are skipped after load.
        loadNextTrackFromQueue(*pToDeck, false);
        return;
    }

    if (m_transitionMode == TransitionMode::DjMix) {
        calculateDjMix(pFromDeck, pToDeck, false, seekToStartPoint);
        return;
    }

    // Within this function, the outro refers to the outro of the currently
    // playing track and the intro refers to the intro of the next track.

    double outroEnd = getOutroEndSecond(pFromDeck);
    double outroStart = getOutroStartSecond(pFromDeck);
    const double fromDeckPosition = fromDeckDuration * pFromDeck->playPosition();

    VERIFY_OR_DEBUG_ASSERT(outroEnd <= fromDeckEndPosition) {
        outroEnd = fromDeckEndPosition;
    }

    if (fromDeckPosition > outroStart) {
        // We have already passed outroStart
        // This can happen if we have just enabled auto DJ
        outroStart = fromDeckPosition;
        if (fromDeckPosition > outroEnd) {
            outroEnd = math_min(outroStart + fabs(m_transitionTime), fromDeckEndPosition);
        }
    }
    double outroLength = outroEnd - outroStart;

    double toDeckPositionSeconds = toDeckDuration * pToDeck->playPosition();
    // Store here a possible fadeBeginPos for the transition after next
    // This is used to check if it will be possible or a re-cue is required.
    // here it is done for FullIntroOutro and FadeAtOutroStart.
    // It is adjusted below for the other modes.
    pToDeck->fadeEndPos = getOutroEndSecond(pToDeck);
    double toDeckOutroStartSecond = getOutroStartSecond(pToDeck);
    if (pToDeck->fadeEndPos == toDeckOutroStartSecond) {
        // outro not defined, use transition time.
        toDeckOutroStartSecond -= m_transitionTime;
    }
    pToDeck->fadeBeginPos = toDeckOutroStartSecond;

    double toDeckStartSeconds = toDeckPositionSeconds;
    const double introStart = getIntroStartSecond(pToDeck);
    const double introEnd = getIntroEndSecond(pToDeck);
    if (seekToStartPoint || toDeckPositionSeconds >= pToDeck->fadeBeginPos) {
        // toDeckPosition >= pToDeck->fadeBeginPos happens when the
        // user has seeked or played the to track behind fadeBeginPos of
        // the fade after the next.
        // In this case we recue the track just before the transition.
        toDeckStartSeconds = introStart;
    }

    double introLength = 0;

    // introEnd is equal introStart in case it has not yet been set
    if (toDeckStartSeconds < introEnd && introStart < introEnd) {
        // Limit the intro length that results from a revers seek
        // to a reasonable values. If the seek was too big, ignore it.
        introLength = introEnd - toDeckStartSeconds;
        if (introLength > (introEnd - introStart) * 2 &&
                introLength > (introEnd - introStart) + m_transitionTime &&
                introLength > outroLength) {
            introLength = 0;
        }
    }

    if (kLogger.debugEnabled()) {
        kLogger.debug() << "calculateTransition"
                        << "introLength" << introLength
                        << "outroLength" << outroLength;
    }

    m_crossfaderStartCenter = false;
    switch (m_transitionMode) {
    case TransitionMode::FullIntroOutro: {
        // Use the outro or intro length for the transition time, whichever is
        // shorter. Let the full outro and intro play; do not cut off any part
        // of either.
        //
        // In the diagrams below,
        // - is part of a track outside the outro/intro,
        // o is part of the outro
        // i is part of the intro
        // | marks the boundaries of the transition
        //
        // When outro > intro:
        // ------ooo|ooo|
        //          |iii|------
        //
        // When outro < intro:
        // ------|ooo|
        //       |iii|iii-----
        //
        // If only the outro or intro length is marked but not both, use the one
        // that is marked for the transition time. If neither is marked, fall
        // back to the transition time from the spinbox.
        double transitionLength = introLength;
        if (outroLength > 0) {
            if (transitionLength <= 0 || transitionLength > outroLength) {
                // Use outro length when the intro is not defined or longer
                // than the outro.
                transitionLength = outroLength;
            }
        }
        if (transitionLength > 0) {
            const double transitionEnd = toDeckStartSeconds + transitionLength;
            if (transitionEnd > pToDeck->fadeBeginPos) {
                // End intro before next outro starts
                transitionLength = pToDeck->fadeBeginPos - toDeckStartSeconds;
                VERIFY_OR_DEBUG_ASSERT(transitionLength > 0) {
                    // We seek to intro start above in this case so this never happens
                    transitionLength = 1;
                }
            }
            pFromDeck->fadeBeginPos = outroEnd - transitionLength;
            pFromDeck->fadeEndPos = outroEnd;
            pToDeck->startPos = toDeckStartSeconds;
        } else {
            useFixedFadeTime(pFromDeck, pToDeck, fromDeckPosition, outroEnd, toDeckStartSeconds);
        }
    } break;
    case TransitionMode::FadeAtOutroStart: {
        // Use the outro or intro length for the transition time, whichever is
        // shorter. If the outro is longer than the intro, cut off the end
        // of the outro.
        //
        // In the diagrams below,
        // - is part of a track outside the outro/intro,
        // o is part of the outro
        // i is part of the intro
        // | marks the boundaries of the transition
        //
        // When outro > intro:
        // ------|ooo|ooo
        //       |iii|------
        //
        // When outro < intro:
        // ------|ooo|
        //       |iii|iii-----
        //
        // If only the outro or intro length is marked but not both, use the one
        // that is marked for the transition time. If neither is marked, fall
        // back to the transition time from the spinbox.
        double transitionLength = outroLength;
        if (transitionLength > 0) {
            if (introLength > 0) {
                if (outroLength > introLength) {
                    // Cut off end of outro
                    transitionLength = introLength;
                }
            }
            const double transitionEnd = toDeckStartSeconds + transitionLength;
            if (transitionEnd > pToDeck->fadeBeginPos) {
                // End intro before next outro starts
                transitionLength = pToDeck->fadeBeginPos - toDeckStartSeconds;
                VERIFY_OR_DEBUG_ASSERT(transitionLength > 0) {
                    // We seek to intro start above in this case so this never happens
                    transitionLength = 1;
                }
            }
            pFromDeck->fadeBeginPos = outroStart;
            pFromDeck->fadeEndPos = outroStart + transitionLength;
            pToDeck->startPos = toDeckStartSeconds;
        } else if (introLength > 0) {
            transitionLength = introLength;
            pFromDeck->fadeBeginPos = outroEnd - transitionLength;
            pFromDeck->fadeEndPos = outroEnd;
            pToDeck->startPos = toDeckStartSeconds;
        } else {
            useFixedFadeTime(pFromDeck, pToDeck, fromDeckPosition, outroEnd, toDeckStartSeconds);
        }
    } break;
    case TransitionMode::FixedStartCenterSkipSilence:
        m_crossfaderStartCenter = true;
        // fall through intended!
        [[fallthrough]];
    case TransitionMode::FixedSkipSilence: {
        double toDeckStartSecond;
        pToDeck->fadeBeginPos = getLastSoundSecond(pToDeck);
        if (seekToStartPoint || toDeckPositionSeconds >= pToDeck->fadeBeginPos) {
            // toDeckPosition >= pToDeck->fadeBeginPos happens when the
            // user has seeked or played the to track behind fadeBeginPos of
            // the fade after the next.
            // In this case we recue the track just before the transition.
            toDeckStartSecond = getFirstSoundSecond(pToDeck);
        } else {
            toDeckStartSecond = toDeckPositionSeconds;
        }
        useFixedFadeTime(
                pFromDeck,
                pToDeck,
                fromDeckPosition,
                getLastSoundSecond(pFromDeck),
                toDeckStartSecond);
    } break;
    case TransitionMode::FixedFullTrack:
    default: {
        double startPoint;
        pToDeck->fadeBeginPos = toDeckEndPosition;
        if (seekToStartPoint || toDeckPositionSeconds >= pToDeck->fadeBeginPos) {
            // toDeckPosition >= pToDeck->fadeBeginPos happens when the
            // user has seeked or played the to track behind fadeBeginPos of
            // the fade after the next.
            // In this case we recue the track just before the transition.
            startPoint = 0.0;
        } else {
            startPoint = toDeckPositionSeconds;
        }
        useFixedFadeTime(pFromDeck, pToDeck, fromDeckPosition, fromDeckEndPosition, startPoint);
    }
    }

    // These are expected to be a fraction of the track length.
    pFromDeck->fadeBeginPos /= fromDeckDuration;
    pFromDeck->fadeEndPos /= fromDeckDuration;
    pToDeck->startPos /= toDeckDuration;
    pToDeck->fadeBeginPos /= toDeckDuration;
    pToDeck->fadeEndPos /= toDeckDuration;

    pFromDeck->isFromDeck = true;
    pToDeck->isFromDeck = false;

    VERIFY_OR_DEBUG_ASSERT(pFromDeck->fadeBeginPos <= 1) {
        pFromDeck->fadeBeginPos = 1;
    }

    if (kLogger.debugEnabled()) {
        kLogger.debug() << "calculateTransition" << pFromDeck->group
                        << pFromDeck->fadeBeginPos << pFromDeck->fadeEndPos
                        << pToDeck->startPos;
    }
}

djmix::TrackInfo AutoDJProcessor::djMixTrackInfo(DeckAttributes* pDeck) const {
    using mixxx::audio::FramePos;
    djmix::TrackInfo info;
    info.sampleRate = pDeck->sampleRate();
    info.rateRatio = pDeck->rateRatio();
    info.trackEnd = pDeck->trackEndPosition();
    info.position = FramePos(info.trackEnd.value() * pDeck->playPosition());

    const auto isInTrack = [&info](FramePos position) {
        return position.isValid() && position.value() >= 0 && position <= info.trackEnd;
    };

    const TrackPointer pTrack = pDeck->getLoadedTrack();
    FramePos firstSound = mixxx::audio::kStartFramePos;
    FramePos lastSound = info.trackEnd;
    if (pTrack) {
        info.pBeats = pTrack->getBeats();
        const QList<CuePointer> cues = pTrack->getCuePoints();
        for (const CuePointer& pCue : cues) {
            const FramePos position = pCue->getPosition();
            if (pCue->getType() == mixxx::CueType::HotCue) {
                // DJs set their cues on the first beat of a bar
                if (isInTrack(position) &&
                        (!info.downbeat.isValid() || position < info.downbeat)) {
                    info.downbeat = position;
                }
            } else if (pCue->getType() == mixxx::CueType::N60dBSound) {
                if (isInTrack(position)) {
                    firstSound = position;
                }
                const FramePos end = pCue->getEndPosition();
                if (isInTrack(end) && end > firstSound) {
                    lastSound = end;
                }
            }
        }
        const FramePos lastLoud = djmix::findLastLoudPosition(*pTrack, info.trackEnd);
        if (lastLoud.isValid() && lastLoud < lastSound) {
            lastSound = lastLoud;
        }
    }

    const FramePos introStart = pDeck->introStartPosition();
    info.start = isInTrack(introStart) ? introStart : firstSound;
    const FramePos introEnd = pDeck->introEndPosition();
    if (isInTrack(introEnd) && introEnd > info.start) {
        info.introEnd = introEnd;
    }
    const FramePos outroEnd = pDeck->outroEndPosition();
    info.end = isInTrack(outroEnd) && outroEnd < lastSound ? outroEnd : lastSound;
    const FramePos outroStart = pDeck->outroStartPosition();
    if (isInTrack(outroStart)) {
        info.outroStart = outroStart;
        if (isInTrack(outroEnd) && outroEnd > outroStart) {
            info.end = outroEnd;
        }
    }
    if (pTrack) {
        info.key = pTrack->getKey();
    }
    info.hasReliableBeats = !pTrack || hasReliableBeats(*pTrack);
    if (info.pBeats) {
        info.bars = djmix::findBars(*info.pBeats,
                info.downbeat.isValid() ? info.downbeat : info.start,
                info.trackEnd);
        djmix::measureBars(*pTrack, &info.bars);
        info.hasVocals = djmix::measureVocals(*pTrack, &info.bars);
    }
    if (pTrack) {
        info.prefersShortMixes = djmix::isShortMixGenre(
                pTrack->getGenre(), pTrack->getLocation());
    }
    return info;
}

bool AutoDJProcessor::hasReliableBeats(const Track& track) const {
    const mixxx::BeatsPointer pBeats = track.getBeats();
    if (!pBeats) {
        return false;
    }
    if (pBeats->hasBars() || track.isBpmLocked()) {
        return true;
    }
    const QString subVersion = pBeats->getSubVersion();
    if (subVersion.isEmpty()) {
        // A grid that starts with the file is made from the BPM in the file
        // tags. It has the right tempo, but the beats are anywhere.
        return pBeats->firstBeat() > mixxx::audio::kStartFramePos;
    }
    if (subVersion == mixxx::rekordboxconstants::beatsSubversion) {
        return true;
    }
    // Beats of another analyzer are about to be replaced
    QString pluginId = BeatDetectionSettings(m_pConfig).getBeatPluginId();
    if (pluginId.isEmpty()) {
        pluginId = AnalyzerBeats::defaultPlugin().id();
    }
    return pluginId != mixxx::AnalyzerMazBeats::pluginInfo().id();
}

void AutoDJProcessor::analyzeUpcomingTracks() {
    if (m_transitionMode != TransitionMode::DjMix || m_eState == ADJ_DISABLED) {
        return;
    }
    const int count = std::min(kAnalyzeAheadTracks, m_pAutoDJTableModel->rowCount());
    const DeckAttributes* pFromDeck = getFromDeck();
    const DeckAttributes* pToDeck = pFromDeck ? getOtherDeck(pFromDeck) : nullptr;
    const TrackPointer pLast = pToDeck ? pToDeck->getLoadedTrack() : TrackPointer();
    const bool smartOrder = pLast && isSmartOrderEnabled();
    Match previous;
    QSet<int> rows;
    std::vector<TrackPointer> upcomingTracks;
    if (smartOrder) {
        previous = {mixxx::Bpm(pLast->getBpm()), pLast->getKey()};
        if (m_pAutoDJTableModel->getTrackId(m_pAutoDJTableModel->index(0, 0)) ==
                pLast->getId()) {
            // Still in the queue until the mix starts
            rows.insert(0);
        }
    }
    for (int i = 0; i < count; ++i) {
        const bool isFirstOfUser = i == 0 && m_firstTrackOfUser.isValid() &&
                m_pAutoDJTableModel->getTrackId(m_pAutoDJTableModel->index(0, 0)) ==
                        m_firstTrackOfUser;
        const int row = smartOrder && !isFirstOfUser
                ? findBestMatchInQueue(previous, rows)
                : i;
        if (row < 0) {
            break;
        }
        rows.insert(row);
        if (smartOrder) {
            previous = matchInQueue(row);
        }
        const TrackPointer pTrack =
                m_pAutoDJTableModel->getTrack(m_pAutoDJTableModel->index(row, 0));
        if (!pTrack) {
            continue;
        }
        upcomingTracks.push_back(pTrack);
        if ((hasReliableBeats(*pTrack) && pTrack->getWaveform()) ||
                m_analyzedAhead.contains(pTrack->getId())) {
            continue;
        }
        m_analyzedAhead.insert(pTrack->getId());
        m_pPlayerManager->analyzeTrack(pTrack);
    }
    m_upcomingTracks = std::move(upcomingTracks);
}

void AutoDJProcessor::calculateDjMix(DeckAttributes* pFromDeck,
        DeckAttributes* pToDeck,
        bool now,
        bool seekToStartPoint) {
    if (now) {
        m_djMixNow = true;
    } else {
        // Don't forget about it when something changes before the next bar
        now = m_djMixNow;
    }
    djmix::TrackInfo from = djMixTrackInfo(pFromDeck);
    djmix::TrackInfo to = djMixTrackInfo(pToDeck);
    // The tempos the user has chosen, without the changes made for a mix
    if (pFromDeck->pMixControls && !now) {
        from.rateRatio = pFromDeck->pMixControls->originalRateRatio();
        from.tempoAdjusted = m_pTempoApproachDeck == pFromDeck;
    }
    if (pToDeck->pMixControls) {
        to.rateRatio = pToDeck->pMixControls->originalRateRatio();
    }
    if (!from.sampleRate.isValid() || !to.sampleRate.isValid() ||
            !from.trackEnd.isValid() || !to.trackEnd.isValid() ||
            from.rateRatio <= 0 || to.rateRatio <= 0) {
        return;
    }

    // Keep the position if the user has cued the incoming track, unless there
    // is hardly anything left to play.
    const bool keepToPosition = !seekToStartPoint && pToDeck->playPosition() < 0.75;
    m_djMixPlan = djmix::makePlan(from, to, m_transitionTime, now, keepToPosition);

    pFromDeck->fadeBeginPos = m_djMixPlan.fromBegin.value() / from.trackEnd.value();
    pFromDeck->fadeEndPos = m_djMixPlan.fromEnd.value() / from.trackEnd.value();
    pToDeck->startPos = m_djMixPlan.toStart.value() / to.trackEnd.value();
    pToDeck->fadeBeginPos = 1.0;
    pToDeck->fadeEndPos = 1.0;
    pFromDeck->isFromDeck = true;
    pToDeck->isFromDeck = false;
    if (!m_djMixActive && !pToDeck->isPlaying()) {
        prepareDjMixTempo(pToDeck);
    }

    if (kLogger.debugEnabled()) {
        kLogger.debug() << "calculateDjMix" << pFromDeck->group
                        << "style" << static_cast<int>(m_djMixPlan.style)
                        << "beats" << m_djMixPlan.leadBeats << "of" << m_djMixPlan.beats
                        << "break" << m_djMixPlan.isBreak
                        << "tempo" << m_djMixPlan.fromTempoFactor << m_djMixPlan.toRateRatio
                        << pFromDeck->fadeBeginPos << pFromDeck->fadeEndPos
                        << pToDeck->startPos;
    }
}

void AutoDJProcessor::prepareDjMixTempo(DeckAttributes* pToDeck) {
    if (m_djMixPlan.style == djmix::Style::Beatmatched) {
        if (!pToDeck->pMixControls) {
            pToDeck->pMixControls = std::make_unique<djmix::DeckControls>(pToDeck->group);
        }
        m_pPreparedDeck = pToDeck;
        pToDeck->pMixControls->enableKeylock();
        pToDeck->pMixControls->setRateRatio(m_djMixPlan.toRateRatio);
    } else if (m_pPreparedDeck == pToDeck) {
        m_pPreparedDeck = nullptr;
        if (pToDeck->pMixControls) {
            pToDeck->pMixControls->restoreRateRatio();
            pToDeck->pMixControls.reset();
        }
    }
}

void AutoDJProcessor::updateTempoApproach(DeckAttributes* pDeck, double playPosition) {
    if (m_transitionMode != TransitionMode::DjMix || m_eState != ADJ_IDLE ||
            !pDeck->isFromDeck || m_djMixPlan.style != djmix::Style::Beatmatched ||
            m_djMixPlan.fromTempoFactor == 1.0) {
        return;
    }
    const double trackEnd = pDeck->trackEndPosition().value();
    const double begin = m_djMixPlan.fromTempoBegin.value() / trackEnd;
    if (playPosition < begin || pDeck->fadeBeginPos <= begin ||
            playPosition >= pDeck->fadeBeginPos) {
        return;
    }
    if (m_pTempoReturnDeck == pDeck) {
        m_pTempoReturnDeck = nullptr;
    }
    if (!pDeck->pMixControls) {
        pDeck->pMixControls = std::make_unique<djmix::DeckControls>(pDeck->group);
        pDeck->pMixControls->enableKeylock();
    }
    if (m_pTempoApproachDeck != pDeck) {
        m_pTempoApproachDeck = pDeck;
        m_tempoApproachFromRate = pDeck->pMixControls->rateRatio();
    }
    // Arrive some beats ahead of the mix
    const double progress = std::min(
            1.0, (playPosition - begin) / (pDeck->fadeBeginPos - begin) / 0.9);
    const double target =
            pDeck->pMixControls->originalRateRatio() * m_djMixPlan.fromTempoFactor;
    pDeck->pMixControls->setRateRatio(m_tempoApproachFromRate +
            (target - m_tempoApproachFromRate) * progress);
}

void AutoDJProcessor::startDjMix(DeckAttributes* pFromDeck, DeckAttributes* pToDeck) {
    const bool fromDeckPlaying = pFromDeck->isPlaying();
    m_djMixActive = true;
    m_djMixNow = false;
    m_djMixToDeckWasPlaying = pToDeck->isPlaying();
    m_pTempoReturnDeck = nullptr;
    m_pTempoApproachDeck = nullptr;
    m_pPreparedDeck = nullptr;
    setCrossfader(0.0);

    auto pFromControls = std::make_unique<djmix::DeckControls>(pFromDeck->group);
    if (pFromDeck->pMixControls) {
        pFromControls->inheritOriginalTempo(*pFromDeck->pMixControls);
    }
    pFromDeck->pMixControls = std::move(pFromControls);
    auto pToControls = std::make_unique<djmix::DeckControls>(pToDeck->group);
    if (pToDeck->pMixControls) {
        pToControls->inheritOriginalTempo(*pToDeck->pMixControls);
    }
    pToDeck->pMixControls = std::move(pToControls);

    if (!m_djMixToDeckWasPlaying) {
        if (std::abs(pToDeck->playPosition() - pToDeck->startPos) > 1e-9) {
            pToDeck->setPlayPosition(pToDeck->startPos);
        }
        pToDeck->pMixControls->setLevels(djmix::incomingLevels(
                m_djMixPlan, 0.0, pToDeck->pMixControls->hasStems()));
    }
    if (m_djMixPlan.style == djmix::Style::Beatmatched && fromDeckPlaying) {
        if (!m_djMixToDeckWasPlaying) {
            // The right tempo from the first beat on
            pToDeck->pMixControls->setRateRatio(m_djMixPlan.toRateRatio);
        }
        pFromDeck->pMixControls->lead();
        pToDeck->pMixControls->follow();
    }
    if (!m_djMixToDeckWasPlaying) {
        pToDeck->play();
    }
}

void AutoDJProcessor::updateDjMix(DeckAttributes* pFromDeck,
        DeckAttributes* pToDeck,
        double fromPlayPosition) {
    VERIFY_OR_DEBUG_ASSERT(pFromDeck->pMixControls && pToDeck->pMixControls) {
        pFromDeck->stop();
        return;
    }
    const double progress = fromPlayPosition >= pFromDeck->fadeEndPos
            ? 1.0
            : m_djMixPlan.progressAt(mixxx::audio::FramePos(
                      fromPlayPosition * pFromDeck->trackEndPosition().value()));
    m_transitionProgress = progress;

    if (!m_djMixToDeckWasPlaying) {
        pToDeck->pMixControls->setLevels(djmix::incomingLevels(
                m_djMixPlan, progress, pToDeck->pMixControls->hasStems()));
    }
    pFromDeck->pMixControls->setLevels(djmix::outgoingLevels(
            m_djMixPlan, progress, pFromDeck->pMixControls->hasStems()));

    if (progress >= 1.0) {
        // The next position update of the incoming track completes the transition
        pFromDeck->stop();
    }
}

void AutoDJProcessor::finishDjMix(DeckAttributes* pFromDeck, DeckAttributes* pToDeck) {
    m_djMixActive = false;
    // The controls of the outgoing deck are restored with the next position
    // update, when the engine has certainly stopped it.
    if (pFromDeck->pMixControls) {
        pFromDeck->pMixControls->stopSync();
    }
    if (!pToDeck->pMixControls) {
        return;
    }
    pToDeck->pMixControls->stopSync();
    pToDeck->pMixControls->restoreLevels();

    const double rateRatio = pToDeck->pMixControls->rateRatio();
    const double duration = getEndSecond(pToDeck);
    if (duration <= 0 ||
            std::abs(rateRatio - pToDeck->pMixControls->originalRateRatio()) < 1e-6) {
        pToDeck->pMixControls->restoreRateRatio();
        pToDeck->pMixControls.reset();
        return;
    }
    m_pTempoReturnDeck = pToDeck;
    m_tempoReturnFromRate = rateRatio;
    m_tempoReturnBegin = pToDeck->playPosition();
    m_tempoReturnEnd = m_tempoReturnBegin + kTempoReturnSeconds / duration;
}

void AutoDJProcessor::updateTempoReturn(DeckAttributes* pDeck, double playPosition) {
    if (m_pTempoReturnDeck != pDeck || m_eState != ADJ_IDLE || !pDeck->pMixControls) {
        return;
    }
    const double progress = std::clamp((playPosition - m_tempoReturnBegin) /
                    (m_tempoReturnEnd - m_tempoReturnBegin),
            0.0,
            1.0);
    if (progress >= 1.0) {
        m_pTempoReturnDeck = nullptr;
        pDeck->pMixControls->restoreRateRatio();
        pDeck->pMixControls.reset();
        return;
    }
    const double originalRate = pDeck->pMixControls->originalRateRatio();
    pDeck->pMixControls->setRateRatio(
            m_tempoReturnFromRate + (originalRate - m_tempoReturnFromRate) * progress);
}

void AutoDJProcessor::releaseDjMix() {
    m_djMixActive = false;
    m_djMixNow = false;
    m_pTempoReturnDeck = nullptr;
    m_pTempoApproachDeck = nullptr;
    m_pPreparedDeck = nullptr;
    for (const auto& pDeck : m_decks) {
        if (!pDeck->pMixControls) {
            continue;
        }
        pDeck->pMixControls->stopSync();
        pDeck->pMixControls->restoreLevels();
        if (!pDeck->isPlaying()) {
            // Changing the tempo of a playing track now would be audible
            pDeck->pMixControls->restoreRateRatio();
        }
        pDeck->pMixControls.reset();
    }
}

void AutoDJProcessor::setCrossfaderToDeck(const DeckAttributes& deck) {
    if (m_transitionMode == TransitionMode::DjMix) {
        setCrossfader(0.0);
    } else {
        setCrossfader(deck.isLeft() ? -1.0 : 1.0);
    }
}

void AutoDJProcessor::useFixedFadeTime(
        DeckAttributes* pFromDeck,
        DeckAttributes* pToDeck,
        double fromDeckSecond,
        double fadeEndSecond,
        double toDeckStartSecond) {
    if (m_transitionTime > 0.0) {
        // Guard against the next track being too short. This transition must finish
        // before the next transition starts.
        double toDeckOutroStart = pToDeck->fadeBeginPos;
        if (pToDeck->fadeBeginPos >= pToDeck->fadeEndPos) {
            // no outro defined, the toDeck will also use the transition time
            toDeckOutroStart -= m_transitionTime;
        }
        if (toDeckOutroStart <= toDeckStartSecond + kMinimumTrackDurationSec) {
            // we have already passed the outro start
            // Check OutroEnd as alternative, which is for all transition mode
            // better than directly defaulting to duration()
            double end = getOutroEndSecond(pToDeck);
            if (end <= toDeckStartSecond + kMinimumTrackDurationSec) {
                // we have also passed the outro end
                end = getEndSecond(pToDeck);
                VERIFY_OR_DEBUG_ASSERT(end > toDeckStartSecond + kMinimumTrackDurationSec) {
                    // as last resort move start point
                    // The caller makes sure that this never happens
                    toDeckStartSecond = end - kMinimumTrackDurationSec;
                }
            }
            // use the remaining time for fading
            toDeckOutroStart = (end - toDeckStartSecond) / 2 + toDeckStartSecond;
        }
        double transitionTime = math_min(toDeckOutroStart - toDeckStartSecond,
                m_transitionTime);
        VERIFY_OR_DEBUG_ASSERT(transitionTime >= kMinimumTrackDurationSec / 2) {
            transitionTime = kMinimumTrackDurationSec / 2;
        }
        // Note: pFromDeck->fadeBeginPos >= pFromDeck->fadeEndPos is handled in
        // playerPositionChanged() causing a jump cut.
        pFromDeck->fadeBeginPos = math_max(fadeEndSecond - transitionTime, fromDeckSecond);
        pFromDeck->fadeEndPos = fadeEndSecond;
        pToDeck->startPos = toDeckStartSecond;
    } else {
        pFromDeck->fadeBeginPos = fadeEndSecond;
        pFromDeck->fadeEndPos = fadeEndSecond;
        pToDeck->startPos = toDeckStartSecond + m_transitionTime;
    }
}

void AutoDJProcessor::playerTrackLoaded(DeckAttributes* pDeck, TrackPointer pTrack) {
    if (kLogger.debugEnabled()) {
        kLogger.debug() << "playerTrackLoaded" << pDeck->group
                        << (pTrack ? pTrack->getLocation() : "(null)");
    }

    pDeck->loading = false;

    if (pDeck->pMixControls && !m_djMixActive) {
        // The faders have not been reset after the last DJ mix
        if (m_pPreparedDeck == pDeck) {
            m_pPreparedDeck = nullptr;
        }
        if (m_pTempoApproachDeck == pDeck) {
            m_pTempoApproachDeck = nullptr;
        }
        pDeck->pMixControls->restoreLevels();
        pDeck->pMixControls->restoreRateRatio();
        pDeck->pMixControls.reset();
    }

    // Since the end position is measured in seconds from 0:00 it is also
    // the track duration.
    double duration = getEndSecond(pDeck);
    if (duration < kMinimumTrackDurationSec) {
        qWarning() << "Skip track with" << duration << "Duration"
                   << pTrack->getLocation();
        // Remove Track with duration smaller than two callbacks
        removeTrackFromTopOfQueue(pTrack);

        // Load the next track. If we are the first AutoDJ track
        // (ADJ_ENABLE_P1LOADED state) then play the track.
        loadNextTrackFromQueue(*pDeck, m_eState == ADJ_ENABLE_P1LOADED);
    } else if (m_eState == ADJ_IDLE) {
        // this deck has just changed the track so it becomes the toDeck
        DeckAttributes* fromDeck = getOtherDeck(pDeck);
        // check if this deck has suitable alignment
        if (fromDeck && getOtherDeck(fromDeck) != pDeck) {
            if (kLogger.debugEnabled()) {
                kLogger.debug() << "playerTrackLoaded()" << pDeck->group << "but not a toDeck";
            }
            // User has changed the orientation, disable Auto DJ
            toggleAutoDJ(false);
            emit autoDJError(ADJ_NOT_TWO_DECKS);
            return;
        }
        pDeck->startPos = kKeepPosition;
        calculateTransition(fromDeck, pDeck, true);
        if (pDeck->startPos != kKeepPosition) {
            // Note: this seek will trigger the playerPositionChanged slot
            // which may call the calculateTransition() again without seek = true;
            pDeck->setPlayPosition(pDeck->startPos);
        }
        // we are here in the relative domain 0..1
        if (!fromDeck->isPlaying() && fromDeck->playPosition() >= 1.0) {
            // repeat a probably missed update
            playerPositionChanged(fromDeck, 1.0);
        }
        analyzeUpcomingTracks();
    } else if (m_eState == ADJ_LEFT_FADING) {
        if (pDeck == getRightDeck()) {
            // restore the play state lost during loading
            pDeck->play();
        }
    } else if (m_eState == ADJ_RIGHT_FADING) {
        if (pDeck == getLeftDeck()) {
            // restore the play state lost during loading
            pDeck->play();
        }
    }
}

void AutoDJProcessor::playerLoadingTrack(DeckAttributes* pDeck,
        TrackPointer pNewTrack,
        TrackPointer pOldTrack) {
    if (kLogger.debugEnabled()) {
        kLogger.debug() << "playerLoadingTrack" << pDeck->group
                        << "new:" << (pNewTrack ? pNewTrack->getLocation() : "(null)")
                        << "old:" << (pOldTrack ? pOldTrack->getLocation() : "(null)");
    }

    pDeck->loading = true;
    m_fadeWhenAnalyzed.stop();
    m_djMixNow = false;

    // The Deck is loading an new track

    // There are four conditions under which we load a track.
    // 1) We are enabling AutoDJ and no decks are playing. Mode is
    //    ADJ_ENABLE_P1LOADED.
    // 2) After #1, we load a track into the other deck. Mode is ADJ_IDLE.
    // 3) We are enabling AutoDJ and a single deck is playing. Mode is ADJ_IDLE.
    // 4) We have just completed fading from one deck to another. Mode is
    //    ADJ_IDLE.

    if (!pNewTrack) {
        // If a track is ejected because of a manual eject command or a load failure
        // this track seems to be undesired. Remove the bad track from the queue.
        removeTrackFromTopOfQueue(pOldTrack);

        // Wait until the track is fully unloaded and the playerEmpty()
        // slot is called before loading an alternative track.
    }
}

void AutoDJProcessor::playerEmpty(DeckAttributes* pDeck) {
    if (kLogger.debugEnabled()) {
        kLogger.debug() << "playerEmpty()" << pDeck->group;
    }

    // The Deck has ejected a track and no new one is loaded.
    // This happens if loading fails or the user manually ejected the track
    // and would normally stop the AutoDJ flow, which is not desired.
    // It should be safe to load a new track from the queue. The only case where
    // we request a load-and-play is case #1 currently so we can easily test for
    // this based on the mode.

    // Load the next track. If we are the first AutoDJ track
    // (ADJ_ENABLE_P1LOADED state) then play the track.
    loadNextTrackFromQueue(*pDeck, m_eState == ADJ_ENABLE_P1LOADED);
}

void AutoDJProcessor::playerRateChanged(DeckAttributes* pAttributes) {
    if (kLogger.debugEnabled()) {
        kLogger.debug() << "playerRateChanged" << pAttributes->group;
    }

    if (m_eState != ADJ_IDLE) {
        // We don't want to recalculate a running transition
        return;
    }
    if (pAttributes->pMixControls) {
        // This is our own change for the DJ mix
        return;
    }

    DeckAttributes* fromDeck = getFromDeck();
    if (!fromDeck) {
        return;
    }
    calculateTransition(fromDeck, getOtherDeck(fromDeck), false);
}

void AutoDJProcessor::playerTrackAnalyzed(DeckAttributes* pAttributes) {
    if (m_eState != ADJ_IDLE || m_transitionMode != TransitionMode::DjMix) {
        return;
    }
    DeckAttributes* pFromDeck = getFromDeck();
    if (!pFromDeck) {
        return;
    }
    DeckAttributes* pToDeck = getOtherDeck(pFromDeck);
    if (!pToDeck || pFromDeck->loading || pToDeck->loading || !pToDeck->getLoadedTrack()) {
        return;
    }
    if (kLogger.debugEnabled()) {
        kLogger.debug() << "playerTrackAnalyzed" << pAttributes->group;
    }
    // Beats and bars are known now.
    recalculateDjMix(pFromDeck, pToDeck);
    if (m_fadeWhenAnalyzed.isActive()) {
        fadeNow();
    }
}

void AutoDJProcessor::recalculateDjMix(DeckAttributes* pFromDeck, DeckAttributes* pToDeck) {
    // Move the incoming track to its new start, unless the user has cued it
    // somewhere else.
    const double tolerance = 0.05 / std::max(1.0, getEndSecond(pToDeck));
    const bool isAtStart = !pToDeck->isPlaying() &&
            std::abs(pToDeck->playPosition() - pToDeck->startPos) < tolerance;
    calculateTransition(pFromDeck, pToDeck, isAtStart);
    if (isAtStart && pToDeck->startPos != kKeepPosition) {
        pToDeck->setPlayPosition(pToDeck->startPos);
    }
}

void AutoDJProcessor::playerOrientationChanged(DeckAttributes* pAttributes) {
    if (kLogger.debugEnabled()) {
        kLogger.debug() << "playerOrientationChanged" << pAttributes->group;
    }

    if (m_eState != ADJ_DISABLED) {
        // Disable auto DJ and emit the error explaining that we no longer have two valid decks.
        toggleAutoDJ(false);
        emit autoDJError(ADJ_NOT_TWO_DECKS);
    }
}

void AutoDJProcessor::playlistFirstTrackChanged() {
    if (kLogger.debugEnabled()) {
        kLogger.debug() << "playlistFirstTrackChanged";
    }
    if (m_movingBestMatch) {
        return;
    }
    if (!m_removingFirstTrack) {
        // The user has moved a track to the top, always respect that
        m_firstTrackOfUser = m_pAutoDJTableModel->getTrackId(
                m_pAutoDJTableModel->index(0, 0));
    }
    if (m_eState != ADJ_DISABLED) {
        DeckAttributes* pLeftDeck = getLeftDeck();
        DeckAttributes* pRightDeck = getRightDeck();

        if (!pLeftDeck->isPlaying()) {
            loadNextTrackFromQueue(*pLeftDeck);
        } else if (!pRightDeck->isPlaying()) {
            loadNextTrackFromQueue(*pRightDeck);
        }
        analyzeUpcomingTracks();
    }
}

void AutoDJProcessor::setTransitionTime(int time) {
    if (kLogger.debugEnabled()) {
        kLogger.debug() << "setTransitionTime" << time;
    }

    // Update the transition time first.
    m_pConfig->setValue(ConfigKey(kPreferenceGroup, kTransitionPreferenceName),
            time);
    m_transitionTime = time;

    // Then re-calculate fade thresholds for the decks.
    if (m_eState == ADJ_IDLE) {
        DeckAttributes* pLeftDeck = getLeftDeck();
        DeckAttributes* pRightDeck = getRightDeck();
        if (!pLeftDeck || !pRightDeck) {
            // User has changed the orientation, disable Auto DJ
            toggleAutoDJ(false);
            emit autoDJError(ADJ_NOT_TWO_DECKS);
            return;
        }
        if (pLeftDeck->isPlaying()) {
            calculateTransition(pLeftDeck, pRightDeck, false);
        }
        if (pRightDeck->isPlaying()) {
            calculateTransition(pRightDeck, pLeftDeck, false);
        }
    }
}

void AutoDJProcessor::setTransitionMode(TransitionMode newMode) {
    m_pConfig->set(ConfigKey(kPreferenceGroup, kTransitionModePreferenceName),
            ConfigValue(static_cast<int>(newMode)));
    const bool djMixChanged = (m_transitionMode == TransitionMode::DjMix) !=
            (newMode == TransitionMode::DjMix);
    m_transitionMode = newMode;

    if (m_eState != ADJ_IDLE) {
        // We don't want to recalculate a running transition
        return;
    }

    if (djMixChanged) {
        for (const auto& pDeck : m_decks) {
            if (pDeck->isPlaying()) {
                setCrossfaderToDeck(*pDeck);
                break;
            }
        }
    }

    // Then re-calculate fade thresholds for the decks.
    DeckAttributes* pLeftDeck = getLeftDeck();
    DeckAttributes* pRightDeck = getRightDeck();

    if (!pLeftDeck || !pRightDeck) {
        // User has changed the orientation, disable Auto DJ
        toggleAutoDJ(false);
        emit autoDJError(ADJ_NOT_TWO_DECKS);
        return;
    }

    if (pLeftDeck->isPlaying() && !pRightDeck->isPlaying()) {
        calculateTransition(pLeftDeck, pRightDeck, true);
        if (pRightDeck->startPos != kKeepPosition) {
            // Note: this seek will trigger the playerPositionChanged slot
            // which may calls the calculateTransition() again without seek = true;
            pRightDeck->setPlayPosition(pRightDeck->startPos);
        }
    } else if (pRightDeck->isPlaying() && pLeftDeck->isPlaying()) {
        calculateTransition(pRightDeck, pLeftDeck, true);
        if (pLeftDeck->startPos != kKeepPosition) {
            // Note: this seek will trigger the playerPositionChanged slot
            // which may calls the calculateTransition() again without seek = true;
            pLeftDeck->setPlayPosition(pLeftDeck->startPos);
        }
    } else {
        // user has manually started the other deck or stopped both.
        // don't know what to do.
    }
}

DeckAttributes* AutoDJProcessor::getLeftDeck() {
    // find first left deck
    for (const auto& pDeck : m_decks) {
        if (pDeck->isLeft()) {
            return pDeck.get();
        }
    }
    return nullptr;
}

DeckAttributes* AutoDJProcessor::getRightDeck() {
    // find first right deck
    for (const auto& pDeck : m_decks) {
        if (pDeck->isRight()) {
            return pDeck.get();
        }
    }
    return nullptr;
}

DeckAttributes* AutoDJProcessor::getOtherDeck(
        const DeckAttributes* pThisDeck) {
    if (pThisDeck->isLeft()) {
        return getRightDeck();
    }
    if (pThisDeck->isRight()) {
        return getLeftDeck();
    }
    return nullptr;
}

DeckAttributes* AutoDJProcessor::getFromDeck() {
    for (const auto& pDeck : m_decks) {
        if (pDeck->isFromDeck) {
            return pDeck.get();
        }
    }
    return nullptr;
}

bool AutoDJProcessor::nextTrackLoaded() {
    if (m_eState == ADJ_DISABLED) {
        // AutoDJ always loads the top track (again) if enabled
        return false;
    }

    DeckAttributes* pLeftDeck = getLeftDeck();
    DeckAttributes* pRightDeck = getRightDeck();
    if (!pLeftDeck || !pRightDeck) {
        return false;
    }

    bool leftDeckPlaying = pLeftDeck->isPlaying();
    bool rightDeckPlaying = pRightDeck->isPlaying();

    // Calculate idle deck
    TrackPointer loadedTrack;
    if (leftDeckPlaying && !rightDeckPlaying) {
        loadedTrack = pRightDeck->getLoadedTrack();
    } else if (!leftDeckPlaying && rightDeckPlaying) {
        loadedTrack = pLeftDeck->getLoadedTrack();
    } else if (getCrossfader() < 0.0) {
        loadedTrack = pRightDeck->getLoadedTrack();
    } else {
        loadedTrack = pLeftDeck->getLoadedTrack();
    }

    return loadedTrack == getNextTrackFromQueue();
}
