#include "library/autodj/djmix.h"

#include <gtest/gtest.h>

#include <QCoreApplication>
#include <QDataStream>
#include <QFile>
#include <QTemporaryDir>
#include <QThread>
#include <algorithm>
#include <cmath>
#include <iostream>
#include <numbers>
#include <vector>

#include "control/controlobject.h"
#include "control/controlpotmeter.h"
#include "database/mixxxdb.h"
#include "library/autodj/autodjprocessor.h"
#include "library/coverartcache.h"
#include "library/dao/trackschema.h"
#include "library/library_prefs.h"
#include "library/trackcollection.h"
#include "library/trackcollectionmanager.h"
#include "mixer/playermanager.h"
#include "test/signalpathtest.h"
#include "track/beats.h"
#include "track/track.h"
#include "util/db/dbconnectionpooled.h"
#include "util/db/dbconnectionpooler.h"

namespace {

using mixxx::audio::FramePos;

constexpr mixxx::audio::SampleRate kSampleRate(44100);

FramePos atSecond(double second) {
    return FramePos(second * kSampleRate);
}

djmix::TrackInfo trackInfo(double bpm, double durationSeconds) {
    djmix::TrackInfo info;
    info.sampleRate = kSampleRate;
    info.pBeats = mixxx::Beats::fromConstTempo(
            kSampleRate, mixxx::audio::kStartFramePos, mixxx::Bpm(bpm));
    info.position = mixxx::audio::kStartFramePos;
    info.start = mixxx::audio::kStartFramePos;
    info.trackEnd = atSecond(durationSeconds);
    info.end = info.trackEnd;
    return info;
}

double beatOf(FramePos position, double bpm) {
    return position.value() / kSampleRate * bpm / 60;
}

} // namespace

TEST(DjMixPlanTest, MatchesTempoUpToLimit) {
    using mixxx::Bpm;
    EXPECT_NEAR(1.05, djmix::matchingRateRatio(Bpm(126), Bpm(120), 1.0).value_or(0), 1e-9);
    // Half and double tempo
    EXPECT_NEAR(1.0, djmix::matchingRateRatio(Bpm(140), Bpm(70), 1.0).value_or(0), 1e-9);
    EXPECT_NEAR(1.0, djmix::matchingRateRatio(Bpm(70), Bpm(140), 1.0).value_or(0), 1e-9);
    EXPECT_FALSE(djmix::matchingRateRatio(Bpm(128), Bpm(95), 1.0));
    EXPECT_FALSE(djmix::matchingRateRatio(Bpm(), Bpm(95), 1.0));
}

TEST(DjMixPlanTest, StartsWithPhraseNearTheEnd) {
    const auto from = trackInfo(120, 200); // 400 beats
    const auto to = trackInfo(124, 200);
    const auto plan = djmix::makePlan(from, to, 10, false, false);
    EXPECT_EQ(djmix::Style::Beatmatched, plan.style);
    // 10 seconds are 20 beats, rounded up to 32
    EXPECT_EQ(32, plan.beats);
    EXPECT_NEAR(368, beatOf(plan.fromBegin, 120), 0.01);
    EXPECT_NEAR(400, beatOf(plan.fromEnd, 120), 0.01);
    EXPECT_NEAR(0, plan.toStart.value(), 1);
}

TEST(DjMixPlanTest, CountsPhrasesFromHotCue) {
    auto from = trackInfo(120, 200);
    from.downbeat = atSecond(1.5); // beat 3
    auto to = trackInfo(120, 200);
    to.downbeat = atSecond(8.5); // beat 17
    const auto plan = djmix::makePlan(from, to, 10, false, false);
    EXPECT_NEAR(0, std::fmod(beatOf(plan.fromBegin, 120) - 3, 16), 0.01);
    EXPECT_LE(plan.fromEnd, from.end);
    // First bar of the track, not the hot cue itself
    EXPECT_NEAR(1, beatOf(plan.toStart, 120), 0.01);
}

TEST(DjMixPlanTest, UsesOutroSetByUser) {
    auto from = trackInfo(120, 200);
    from.outroStart = atSecond(150);
    from.end = atSecond(160);
    const auto plan = djmix::makePlan(from, trackInfo(120, 200), 30, false, false);
    EXPECT_NEAR(300, beatOf(plan.fromBegin, 120), 0.01);
    EXPECT_NEAR(320, beatOf(plan.fromEnd, 120), 0.01);
}

TEST(DjMixPlanTest, FadeNowStartsWithNextBar) {
    auto from = trackInfo(120, 200);
    from.position = atSecond(50.1); // beat 100.2
    const auto plan = djmix::makePlan(from, trackInfo(120, 200), 10, true, false);
    EXPECT_EQ(16, plan.beats);
    EXPECT_NEAR(104, beatOf(plan.fromBegin, 120), 0.01);
}

TEST(DjMixPlanTest, LateStartShortensMix) {
    auto from = trackInfo(120, 200);
    from.position = atSecond(193.2); // beat 386.4
    const auto plan = djmix::makePlan(from, trackInfo(120, 200), 10, false, false);
    EXPECT_EQ(djmix::Style::Beatmatched, plan.style);
    EXPECT_GE(plan.fromBegin, from.position);
    EXPECT_GE(plan.beats, 8);
    EXPECT_LE(plan.fromEnd, from.end);
}

TEST(DjMixPlanTest, CutsIfTempoTooDifferent) {
    const auto plan = djmix::makePlan(
            trackInfo(128, 200), trackInfo(92, 200), 10, false, false);
    EXPECT_EQ(djmix::Style::Cut, plan.style);
    EXPECT_NEAR(0, std::fmod(beatOf(plan.fromBegin, 128) + 0.01, 16), 0.02);
}

TEST(DjMixPlanTest, FadesWithoutBeats) {
    auto from = trackInfo(120, 200);
    auto to = trackInfo(120, 200);
    to.pBeats.reset();
    const auto plan = djmix::makePlan(from, to, 10, false, false);
    EXPECT_EQ(djmix::Style::Fade, plan.style);
    EXPECT_NEAR(190 * kSampleRate, plan.fromBegin.value(), 1);
    EXPECT_NEAR(200 * kSampleRate, plan.fromEnd.value(), 1);
}

TEST(DjMixPlanTest, ValidForAnyPosition) {
    // Whatever the position and duration, the transition must be within the
    // outgoing track and ahead of its current position.
    for (const double fromDuration : {0.5, 3.0, 20.0, 200.0}) {
        for (const double toDuration : {0.5, 3.0, 20.0, 200.0}) {
            for (const double toBpm : {120.0, 95.0}) {
                for (int i = 0; i <= 100; ++i) {
                    for (const bool now : {false, true}) {
                        auto from = trackInfo(121, fromDuration);
                        from.position = atSecond(fromDuration * i / 100);
                        from.end = atSecond(fromDuration * 0.95);
                        const auto plan = djmix::makePlan(
                                from, trackInfo(toBpm, toDuration), 10, now, false);
                        EXPECT_GE(plan.fromBegin.value(), from.position.value() - 1);
                        EXPECT_GE(plan.fromEnd, plan.fromBegin);
                        EXPECT_LE(plan.fromEnd, from.trackEnd);
                        EXPECT_GE(plan.toStart.value(), 0);
                        EXPECT_LT(plan.toStart, atSecond(toDuration));
                    }
                }
            }
        }
    }
}

TEST(DjMixLevelsTest, NeverTwoBassesOrVocals) {
    djmix::Plan plan;
    plan.style = djmix::Style::Beatmatched;
    plan.beats = 32;
    for (int i = 0; i <= 1000; ++i) {
        const double progress = i / 1000.0;
        for (const bool hasStems : {false, true}) {
            const auto in = djmix::incomingLevels(plan, progress, hasStems);
            const auto out = djmix::outgoingLevels(plan, progress, hasStems);
            const double bass = hasStems ? in.stems[1] + out.stems[1] : in.low + out.low;
            EXPECT_NEAR(1.0, bass, 1e-9);
            if (hasStems) {
                EXPECT_DOUBLE_EQ(0.0, in.stems[3] * out.stems[3]);
            }
        }
    }
    for (const auto style : {djmix::Style::Beatmatched, djmix::Style::Cut, djmix::Style::Fade}) {
        plan.style = style;
        for (const bool hasStems : {false, true}) {
            const auto in = djmix::incomingLevels(plan, 1.0, hasStems);
            EXPECT_DOUBLE_EQ(1.0, in.volume);
            EXPECT_DOUBLE_EQ(1.0, in.low * in.mid * in.high);
            for (const double stem : in.stems) {
                EXPECT_DOUBLE_EQ(1.0, stem);
            }
            EXPECT_DOUBLE_EQ(0.0, djmix::outgoingLevels(plan, 1.0, hasStems).volume);
        }
    }
}

namespace {

class TwoDecks : public PlayerManagerInterface {
  public:
    TwoDecks(Deck* pDeck1, Deck* pDeck2)
            : m_decks{pDeck1, pDeck2} {
    }
    BaseTrackPlayer* getPlayer(const QString&) const override {
        return nullptr;
    }
    BaseTrackPlayer* getPlayer(const ChannelHandle&) const override {
        return nullptr;
    }
    BaseTrackPlayer* getDeckBase(int deck) const override {
        return m_decks[deck];
    }
    PreviewDeck* getPreviewDeck(int) const override {
        return nullptr;
    }
    Sampler* getSampler(int) const override {
        return nullptr;
    }
    int numberOfDecks() const override {
        return 2;
    }
    int numberOfSamplers() const override {
        return 0;
    }
    int numberOfPreviewDecks() const override {
        return 0;
    }

  private:
    Deck* m_decks[2];
};

} // namespace

/// Lets Auto DJ mix real audio files with the real engine, and listens to the
/// output of both decks.
class DjMixEngineTest : public BaseSignalPathTest {
  protected:
    DjMixEngineTest()
            : m_mixxxDb(config(), true),
              m_dbConnectionPooler(m_mixxxDb.connectionPool()),
              m_keyNotationCO(mixxx::library::prefs::kKeyNotationConfigKey),
              m_players(m_pMixerDeck1.get(), m_pMixerDeck2.get()) {
        CoverArtCache::createInstance();
    }

    ~DjMixEngineTest() override {
        m_pProcessor.reset();
        m_pTrackCollectionManager.reset();
        CoverArtCache::destroy();
    }

    void SetUp() override {
        BaseSignalPathTest::SetUp();
        const mixxx::DbConnectionPoolPtr pool = m_dbConnectionPooler;
        ASSERT_TRUE(MixxxDb::initDatabaseSchema(mixxx::DbConnectionPooled(pool)));
        m_pTrackCollectionManager = std::make_unique<TrackCollectionManager>(
                nullptr, config(), pool, [](Track* pTrack) { delete pTrack; });
        auto& playlistDao =
                m_pTrackCollectionManager->internalCollection()->getPlaylistDAO();
        int playlistId = playlistDao.getPlaylistIdFromName(AUTODJ_TABLE);
        if (playlistId < 0) {
            playlistId = playlistDao.createPlaylist(AUTODJ_TABLE, PlaylistDAO::PLHT_AUTO_DJ);
        }

        ControlObject::set(ConfigKey(m_sGroup1, "orientation"), EngineChannel::LEFT);
        ControlObject::set(ConfigKey(m_sGroup2, "orientation"), EngineChannel::RIGHT);
        ControlObject::set(ConfigKey(m_sGroup1, "volume"), 1.0);
        ControlObject::set(ConfigKey(m_sGroup2, "volume"), 1.0);

        m_pProcessor = std::make_unique<AutoDJProcessor>(nullptr,
                config(),
                &m_players,
                m_pTrackCollectionManager.get(),
                playlistId);
        m_pProcessor->setTransitionMode(AutoDJProcessor::TransitionMode::DjMix);
        QObject::connect(m_pProcessor.get(),
                &AutoDJProcessor::loadTrackToPlayer,
                m_pProcessor.get(),
                [this](TrackPointer pTrack,
                        const QString& group,
#ifdef __STEM__
                        mixxx::StemChannelSelection stemMask,
#endif
                        bool play) {
                    if (!pTrack) {
                        return;
                    }
                    Deck* pDeck = group == m_sGroup1 ? m_pMixerDeck1.get() : m_pMixerDeck2.get();
                    pDeck->slotLoadTrack(pTrack,
#ifdef __STEM__
                            stemMask,
#endif
                            play);
                });
    }

    /// Writes a track with a short tone burst on every beat and queues it.
    void queueTrack(const QString& name, const std::vector<double>& beatSeconds) {
        const QString path = m_dir.filePath(name + QStringLiteral(".wav"));
        const int frames = static_cast<int>(beatSeconds.back() * kSampleRate);
        std::vector<qint16> samples(frames, 0);
        for (const double second : beatSeconds) {
            const int begin = static_cast<int>(std::round(second * kSampleRate));
            for (int i = 0; i < 1000 && begin + i < frames; ++i) {
                samples[begin + i] = static_cast<qint16>(12000 * (1.0 - i / 1000.0) *
                        std::sin(2 * std::numbers::pi * 1000 * i / kSampleRate + 1.5));
            }
        }
        QFile file(path);
        ASSERT_TRUE(file.open(QFile::WriteOnly));
        QDataStream out(&file);
        out.setByteOrder(QDataStream::LittleEndian);
        const quint32 dataBytes = static_cast<quint32>(frames) * 2;
        out.writeRawData("RIFF", 4);
        out << quint32(36 + dataBytes);
        out.writeRawData("WAVEfmt ", 8);
        out << quint32(16) << quint16(1) << quint16(1) << quint32(kSampleRate)
            << quint32(kSampleRate * 2) << quint16(2) << quint16(16);
        out.writeRawData("data", 4);
        out << dataBytes;
        for (const qint16 sample : samples) {
            out << sample;
        }
        file.close();

        const TrackPointer pTrack =
                m_pTrackCollectionManager->getOrAddTrack(TrackRef::fromFilePath(path));
        ASSERT_TRUE(pTrack);
        QVector<FramePos> beats;
        for (const double second : beatSeconds) {
            beats.append(FramePos(std::round(second * kSampleRate)));
        }
        ASSERT_TRUE(pTrack->trySetBeats(
                mixxx::Beats::fromBeatPositions(kSampleRate, beats)));
        m_tracks.push_back(pTrack);
        m_pProcessor->getTableModel()->appendTrack(pTrack->getId());
    }

    static std::vector<double> steadyBeats(double bpm, int count) {
        std::vector<double> beats;
        for (int i = 0; i < count; ++i) {
            beats.push_back(i * 60 / bpm);
        }
        return beats;
    }

    /// A drummer speeding up and slowing down by some percent
    static std::vector<double> humanBeats(double bpm, int count) {
        std::vector<double> beats;
        double second = 0;
        for (int i = 0; i < count; ++i) {
            beats.push_back(second);
            second += 60 / (bpm * (1 + 0.02 * std::sin(i / 7.0) + 0.008 * std::sin(i * 1.7)));
        }
        return beats;
    }

    void listen(int deck, std::span<const CSAMPLE> buffer) {
        for (int i = 0; i < kProcessBufferSize; i += 2) {
            const double level = std::abs(buffer[i]);
            // A beat starts after 100 ms without signal
            if (level > 0.002) {
                const qint64 frame = m_frame + i / 2;
                if (frame - m_lastSignal[deck] > 4410) {
                    m_onsets[deck].push_back(static_cast<double>(frame) / kSampleRate);
                }
                m_lastSignal[deck] = frame;
            }
        }
    }

    template<typename Condition>
    bool runUntil(Condition condition, double maxSeconds) {
        const qint64 end = m_frame + static_cast<qint64>(maxSeconds * kSampleRate);
        while (m_frame < end) {
            ProcessBuffer();
            listen(0, m_pEngineMixer->getDeckBuffer(0));
            listen(1, m_pEngineMixer->getDeckBuffer(1));
            m_frame += kProcessBufferSize / 2;
            // Give the disk reader some time, this is faster than real time
            QThread::usleep(300);
            QCoreApplication::processEvents();
            if (condition()) {
                return true;
            }
        }
        return false;
    }

    static double control(const QString& group, const QString& item) {
        return ControlObject::get(ConfigKey(group, item));
    }

    bool isFading() const {
        return m_pProcessor->getState() == AutoDJProcessor::ADJ_LEFT_FADING ||
                m_pProcessor->getState() == AutoDJProcessor::ADJ_RIGHT_FADING;
    }

    /// Offsets of the beats heard on deck 2 from the closest one on deck 1
    std::vector<double> beatOffsets() const {
        std::vector<double> offsets;
        for (const double onset : m_onsets[1]) {
            double best = 1;
            for (const double reference : m_onsets[0]) {
                if (std::abs(onset - reference) < std::abs(best)) {
                    best = onset - reference;
                }
            }
            if (onset < m_onsets[0].back()) {
                offsets.push_back(best);
            }
        }
        double worst = 0;
        double sum = 0;
        for (const double offset : offsets) {
            worst = std::max(worst, std::abs(offset));
            sum += offset;
        }
        std::cout << offsets.size() << " beats compared, offset mean "
                  << sum / offsets.size() * 1000 << " ms, worst "
                  << worst * 1000 << " ms\n";
        return offsets;
    }

    const MixxxDb m_mixxxDb;
    const mixxx::DbConnectionPooler m_dbConnectionPooler;
    ControlObject m_keyNotationCO;
    QTemporaryDir m_dir;
    TwoDecks m_players;
    std::unique_ptr<TrackCollectionManager> m_pTrackCollectionManager;
    std::unique_ptr<AutoDJProcessor> m_pProcessor;
    std::vector<TrackPointer> m_tracks;
    qint64 m_frame = 0;
    qint64 m_lastSignal[2] = {-10000, -10000};
    std::vector<double> m_onsets[2];
};

TEST_F(DjMixEngineTest, MixesOnTheBeatAndReturnsToOriginalTempo) {
    queueTrack("a", steadyBeats(124, 80));
    queueTrack("b", steadyBeats(120, 160));
    queueTrack("c", steadyBeats(122, 80));
    ASSERT_EQ(AutoDJProcessor::ADJ_OK, m_pProcessor->toggleAutoDJ(true));

    ASSERT_TRUE(runUntil([this] { return isFading(); }, 60));
    // The incoming track must not be audible with full bass and volume
    EXPECT_LT(control(m_sGroup2, "volume"), 0.2);
    ASSERT_TRUE(runUntil([this] { return !isFading(); }, 60));

    EXPECT_NEAR(124.0 / 120, control(m_sGroup2, "rate_ratio"), 0.001);
    const auto offsets = beatOffsets();
    EXPECT_GE(offsets.size(), 20u);
    for (const double offset : offsets) {
        EXPECT_NEAR(0, offset, 0.010);
    }
    EXPECT_EQ(0.0, control(m_sGroup1, "play"));
    EXPECT_EQ(1.0, control(m_sGroup2, "play"));

    // Back to the original tempo, all faders open again
    ASSERT_TRUE(runUntil(
            [this] { return control(m_sGroup2, "rate_ratio") == 1.0; }, 30));
    EXPECT_FALSE(isFading());
    for (const QString& group : {m_sGroup1, m_sGroup2}) {
        EXPECT_DOUBLE_EQ(1.0, control(group, "volume"));
        EXPECT_DOUBLE_EQ(0.0, control(group, "keylock"));
        EXPECT_DOUBLE_EQ(0.0, control(group, "sync_enabled"));
    }
    EXPECT_DOUBLE_EQ(0.0, control(m_sMainGroup, "crossfader"));

    // And back to the first deck
    ASSERT_TRUE(runUntil([this] { return isFading(); }, 90));
    ASSERT_TRUE(runUntil([this] { return !isFading(); }, 60));
    EXPECT_EQ(1.0, control(m_sGroup1, "play"));
    EXPECT_EQ(0.0, control(m_sGroup2, "play"));
}

TEST_F(DjMixEngineTest, FollowsDrummerWithUnsteadyTempo) {
    queueTrack("a", humanBeats(112, 80));
    queueTrack("b", steadyBeats(110, 160));
    ASSERT_EQ(AutoDJProcessor::ADJ_OK, m_pProcessor->toggleAutoDJ(true));
    ASSERT_TRUE(runUntil([this] { return isFading(); }, 60));
    ASSERT_TRUE(runUntil([this] { return !isFading(); }, 60));

    const auto offsets = beatOffsets();
    EXPECT_GE(offsets.size(), 20u);
    for (const double offset : offsets) {
        EXPECT_NEAR(0, offset, 0.030);
    }
}

TEST_F(DjMixEngineTest, DisablingWhileMixingRestoresControls) {
    queueTrack("a", steadyBeats(124, 80));
    queueTrack("b", steadyBeats(120, 160));
    ASSERT_EQ(AutoDJProcessor::ADJ_OK, m_pProcessor->toggleAutoDJ(true));
    ASSERT_TRUE(runUntil([this] { return isFading(); }, 60));
    runUntil([] { return false; }, 1);
    EXPECT_LT(control(m_sGroup2, "volume"), 1.0);
    m_pProcessor->toggleAutoDJ(false);
    runUntil([] { return false; }, 0.1);
    for (const QString& group : {m_sGroup1, m_sGroup2}) {
        EXPECT_DOUBLE_EQ(1.0, control(group, "volume"));
        EXPECT_DOUBLE_EQ(1.0, control(group, "play"));
        EXPECT_DOUBLE_EQ(0.0, control(group, "sync_enabled"));
    }
}

TEST_F(DjMixEngineTest, FadeNowWaitsForTheBar) {
    queueTrack("a", steadyBeats(124, 160));
    queueTrack("b", steadyBeats(120, 160));
    ASSERT_EQ(AutoDJProcessor::ADJ_OK, m_pProcessor->toggleAutoDJ(true));
    runUntil([] { return false; }, 10);
    m_pProcessor->fadeNow();
    ASSERT_TRUE(runUntil([this] { return isFading(); }, 2.5));
    ASSERT_TRUE(runUntil([this] { return !isFading(); }, 12));
    const auto offsets = beatOffsets();
    EXPECT_GE(offsets.size(), 8u);
    for (const double offset : offsets) {
        EXPECT_NEAR(0, offset, 0.010);
    }
}

TEST_F(DjMixEngineTest, CutsBetweenDistantTempos) {
    queueTrack("a", steadyBeats(128, 60));
    queueTrack("b", steadyBeats(92, 80));
    ASSERT_EQ(AutoDJProcessor::ADJ_OK, m_pProcessor->toggleAutoDJ(true));
    ASSERT_TRUE(runUntil([this] { return isFading(); }, 60));
    ASSERT_TRUE(runUntil([this] { return !isFading(); }, 5));
    EXPECT_DOUBLE_EQ(1.0, control(m_sGroup2, "rate_ratio"));
    EXPECT_EQ(1.0, control(m_sGroup2, "play"));
}
