#include "library/autodj/djmix.h"

#include <gtest/gtest.h>

#include <QCoreApplication>
#include <QDataStream>
#include <QFile>
#include <QSqlQuery>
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
#include "library/basetrackcache.h"
#include "library/coverartcache.h"
#include "library/dao/trackschema.h"
#include "library/library_prefs.h"
#include "library/trackcollection.h"
#include "library/trackcollectionmanager.h"
#include "mixer/playermanager.h"
#include "test/signalpathtest.h"
#include "track/beats.h"
#include "track/track.h"
#include "track/vocals.h"
#include "util/db/dbconnectionpooled.h"
#include "util/db/dbconnectionpooler.h"

namespace {

using mixxx::audio::FramePos;
using mixxx::track::io::key::ChromaticKey;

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
    info.bars = djmix::findBars(*info.pBeats, info.start, info.trackEnd);
    info.prefersShortMixes = true;
    return info;
}

/// Quiet bars at the beginning of a track
void addBreak(djmix::TrackInfo* pInfo, int bars) {
    for (int i = 0; i < bars; ++i) {
        pInfo->bars[i].low = -20;
        pInfo->bars[i].mid = -5;
    }
}

double beatOf(FramePos position, double bpm) {
    return position.value() / kSampleRate * bpm / 60;
}

} // namespace

TEST(DjMixPlanTest, MatchesTempoUpToLimit) {
    using mixxx::Bpm;
    const auto match = [](double from, double to, bool canChangeOutgoing = true) {
        return djmix::matchTempo(Bpm(from), Bpm(to), 1.0, canChangeOutgoing);
    };
    ASSERT_TRUE(match(123.6, 120));
    EXPECT_NEAR(1.03, match(123.6, 120)->toRateRatio, 1e-9);
    EXPECT_DOUBLE_EQ(1.0, match(123.6, 120)->fromFactor);
    // Half and double tempo
    EXPECT_NEAR(1.0, match(140, 70)->toRateRatio, 1e-9);
    EXPECT_NEAR(1.0, match(70, 140)->toRateRatio, 1e-9);
    // Both tracks meet halfway
    for (const auto& [from, to] : {std::pair(114.0, 123.0), std::pair(107.0, 100.0)}) {
        const auto shared = match(from, to);
        ASSERT_TRUE(shared);
        EXPECT_NEAR(from * shared->fromFactor, to * shared->toRateRatio, 1e-6);
        EXPECT_NEAR(1.0, shared->fromFactor * shared->toRateRatio, 1e-6);
        EXPECT_LE(std::abs(shared->toRateRatio - 1), djmix::kMaxTempoChange);
        EXPECT_LE(std::abs(shared->fromFactor - 1), djmix::kMaxTempoChange);
    }
    EXPECT_FALSE(match(114, 123, false));
    EXPECT_FALSE(match(114, 131));
    EXPECT_FALSE(match(128, 95));
    EXPECT_FALSE(djmix::matchTempo(Bpm(), Bpm(95), 1.0, true));
}

TEST(DjMixPlanTest, SwapsWhenTheBreakIsOver) {
    const auto from = trackInfo(120, 200);
    auto to = trackInfo(124, 200);
    addBreak(&to, 12);
    const auto plan = djmix::makePlan(from, to, 10, false, false);
    EXPECT_EQ(djmix::Style::Beatmatched, plan.style);
    EXPECT_TRUE(plan.isBreak);
    EXPECT_EQ(48, plan.leadBeats);
    EXPECT_NEAR(0, plan.toStart.value(), 1);
    EXPECT_NEAR(48, beatOf(plan.fromSwap, 120) - beatOf(plan.fromBegin, 120), 0.01);
    EXPECT_NEAR(1.0 * plan.leadBeats / plan.beats, plan.progressAt(plan.fromSwap), 1e-6);

    // The plan stays the same after the track has been moved to its start
    to.position = plan.toStart;
    const auto again = djmix::makePlan(from, to, 10, false, true);
    EXPECT_EQ(plan.fromSwap, again.fromSwap);
    EXPECT_EQ(plan.toStart, again.toStart);

    // No time left for all of it
    auto late = from;
    late.position = atSecond(180);
    const auto shorter = djmix::makePlan(late, to, 10, false, false);
    EXPECT_LT(shorter.leadBeats, 48);
    EXPECT_NEAR(48 - shorter.leadBeats, beatOf(shorter.toStart, 124), 0.01);
}

TEST(DjMixPlanTest, CutsToTheEndOfTheBreak) {
    auto to = trackInfo(92, 200);
    addBreak(&to, 8);
    const auto plan = djmix::makePlan(trackInfo(128, 200), to, 10, false, false);
    EXPECT_EQ(djmix::Style::Cut, plan.style);
    EXPECT_NEAR(32, beatOf(plan.toStart, 92), 0.01);
}

TEST(DjMixPlanTest, SwapsWithPhraseBeforeFadeOut) {
    auto from = trackInfo(120, 200); // 100 bars
    for (int bar = 0; bar < 100; ++bar) {
        // The arrangement changes in bars 2, 6, 10...
        from.bars[bar].mid = (bar + 2) / 4 % 2 ? 2 : -2;
        if (bar >= 90) {
            from.bars[bar].low = from.bars[bar].mid = from.bars[bar].high = -2.0 * (bar - 87);
        }
    }
    const auto plan = djmix::makePlan(from, trackInfo(120, 200), 10, false, false);
    EXPECT_NEAR(2, std::fmod(beatOf(plan.fromSwap, 120) / 4, 4), 0.01);
    EXPECT_LE(beatOf(plan.fromEnd, 120), 90 * 4 + 0.01);
    EXPECT_GE(beatOf(plan.fromEnd, 120), 85 * 4);
}

TEST(DjMixPlanTest, KnowsIrregularBars) {
    // 8 beats, a short bar with 2 beats, then 4 beats each
    const auto pBeats = mixxx::Beats::fromBeatMarkers(kSampleRate,
            {mixxx::BeatMarker(FramePos(1000), 8), mixxx::BeatMarker(FramePos(161000), 2)},
            FramePos(201000),
            mixxx::Bpm(60.0 * kSampleRate / 20000),
            QStringLiteral("bars=1"));
    const auto bars = djmix::findBars(*pBeats, FramePos(77777), FramePos(300000));
    const std::vector<double> expected = {1000, 81000, 161000, 201000, 281000};
    ASSERT_EQ(expected.size(), bars.size());
    for (size_t i = 0; i < expected.size(); ++i) {
        EXPECT_NEAR(expected[i], bars[i].position.value(), 1);
    }

    // Still there after saving
    const auto pLoaded = mixxx::Beats::fromByteArray(kSampleRate,
            pBeats->getVersion(),
            pBeats->getSubVersion(),
            pBeats->toByteArray());
    ASSERT_TRUE(pLoaded);
    EXPECT_EQ(pBeats->getMarkers(), pLoaded->getMarkers());
    EXPECT_EQ(pBeats->getLastMarkerPosition(), pLoaded->getLastMarkerPosition());
    EXPECT_NEAR(pBeats->getLastMarkerBpm().value(), pLoaded->getLastMarkerBpm().value(), 1e-3);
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
    from.bars = djmix::findBars(*from.pBeats, atSecond(1.5), from.trackEnd); // beat 3
    auto to = trackInfo(120, 200);
    to.bars = djmix::findBars(*to.pBeats, atSecond(8.5), to.trackEnd); // beat 17
    const auto plan = djmix::makePlan(from, to, 10, false, false);
    EXPECT_NEAR(0, std::fmod(beatOf(plan.fromBegin, 120) - 3, 4), 0.01);
    EXPECT_LE(plan.fromEnd, from.end);
    // First bar of the track, not the hot cue itself
    EXPECT_NEAR(1, beatOf(plan.toStart, 120), 0.01);
}

TEST(DjMixPlanTest, LeavesBeforeTheDrumsDo) {
    auto from = trackInfo(120, 200);
    // Only a melody from beat 320 on, still as loud as before
    for (int bar = 80; bar < 100; ++bar) {
        from.bars[bar].drums = 0.1;
    }
    EXPECT_EQ(80, djmix::findDrumsEnd(from.bars));
    const auto plan = djmix::makePlan(from, trackInfo(120, 200), 10, false, false);
    EXPECT_EQ(djmix::Style::Beatmatched, plan.style);
    EXPECT_LE(beatOf(plan.fromEnd, 120), 320.01);
    EXPECT_GE(beatOf(plan.fromEnd, 120), 300);

    // Already too late
    from.position = atSecond(165);
    EXPECT_GE(djmix::makePlan(from, trackInfo(120, 200), 10, false, false).fromBegin,
            from.position);
}

TEST(DjMixPlanTest, PlaysVocalIntroOverTheDrums) {
    const auto from = trackInfo(120, 200);
    auto to = trackInfo(120, 200);
    for (int bar = 0; bar < 20; ++bar) {
        to.bars[bar].drums = 0.1;
    }
    // One lonely drum fill is not the beginning
    to.bars[5].drums = 1;
    EXPECT_EQ(20, djmix::findFirstDrums(to.bars, 0));
    auto plan = djmix::makePlan(from, to, 10, false, false);
    EXPECT_TRUE(plan.isBreak);
    EXPECT_EQ(32, plan.leadBeats);
    EXPECT_NEAR(80 - 32, beatOf(plan.toStart, 120), 0.01);

    // Voices don't fit together in distant keys
    auto fromKey = from;
    fromKey.key = ChromaticKey::C_MAJOR;
    to.key = ChromaticKey::F_SHARP_MAJOR;
    plan = djmix::makePlan(fromKey, to, 10, false, false);
    EXPECT_FALSE(plan.harmonic);
    EXPECT_FALSE(plan.isBreak);
    EXPECT_NEAR(80, beatOf(plan.toStart, 120), 0.01);
    EXPECT_GE(plan.beats, 24);
}

TEST(DjMixPlanTest, LeavesOutIntroWithSingleHits) {
    auto to = trackInfo(120, 200);
    for (int bar = 0; bar < 8; ++bar) {
        to.bars[bar].drums = 0.1;
    }
    // Only a fill leading to the first kick
    to.bars[7].offbeatHits = {0, 1};
    EXPECT_EQ(0, djmix::findQuietIntro(to.bars, 0, 8));
    EXPECT_NEAR(0, beatOf(djmix::makePlan(trackInfo(120, 200), to, 10, false, false).toStart, 120), 0.01);

    to.bars[7].offbeatHits = {1, 0};
    EXPECT_EQ(8, djmix::findQuietIntro(to.bars, 0, 8));
    const auto plan = djmix::makePlan(trackInfo(120, 200), to, 10, false, false);
    EXPECT_NEAR(32, beatOf(plan.toStart, 120), 0.01);
    EXPECT_EQ(32, plan.beats);
}

namespace {

/// A track with a drum intro of 32 bars and an outro of 24 bars
djmix::TrackInfo clubTrack(double bpm, int bars, int introBars = 32, int outroBars = 24) {
    auto info = trackInfo(bpm, bars * 4 * 60 / bpm);
    info.prefersShortMixes = false;
    for (int bar = 0; bar < static_cast<int>(info.bars.size()); ++bar) {
        if (bar < introBars || bar >= bars - outroBars) {
            info.bars[bar].mid = -8;
            info.bars[bar].low = -5;
        }
    }
    return info;
}

} // namespace

TEST(DjMixPlanTest, MixesAsLongAsTheClubIntro) {
    const auto from = clubTrack(126, 180);
    const auto to = clubTrack(128, 180);
    EXPECT_EQ(32, djmix::findIntroEnd(to.bars, 0));
    EXPECT_EQ(156, djmix::findOutroStart(from.bars, 180));
    auto plan = djmix::makePlan(from, to, 10, false, false);
    EXPECT_EQ(djmix::Style::Beatmatched, plan.style);
    EXPECT_TRUE(plan.isClubIntro);
    EXPECT_EQ(128, plan.leadBeats);
    EXPECT_EQ(160, plan.beats);
    EXPECT_NEAR(0, plan.toStart.value(), 1);
    // The intro ends together with the last big part of the old track
    EXPECT_NEAR(156 * 4, beatOf(plan.fromSwap, 126), 0.01);

    // A shorter intro makes a shorter mix
    plan = djmix::makePlan(from, clubTrack(128, 180, 16), 10, false, false);
    EXPECT_EQ(64, plan.leadBeats);
    EXPECT_NEAR(156 * 4, beatOf(plan.fromSwap, 126), 0.01);

    // Not with funk
    auto funk = to;
    funk.prefersShortMixes = true;
    plan = djmix::makePlan(from, funk, 10, false, false);
    EXPECT_FALSE(plan.isClubIntro);
    EXPECT_LE(plan.leadBeats, 64);

    // Everything from the first bar on, there is no real intro
    EXPECT_EQ(8, djmix::findIntroEnd(trackInfo(126, 300).bars, 0));
}

TEST(DjMixPlanTest, NoClubIntroInsideOfBreak) {
    auto from = clubTrack(126, 180);
    // Break of 16 bars, then 12 bars with drums before the outro
    for (int bar = 128; bar < 144; ++bar) {
        from.bars[bar].drums = 0.1;
        from.bars[bar].low = -20;
    }
    const auto plan = djmix::makePlan(from, clubTrack(126, 180), 10, false, false);
    EXPECT_TRUE(plan.isClubIntro);
    EXPECT_NEAR(156 * 4, beatOf(plan.fromSwap, 126), 0.01);
    EXPECT_GE(beatOf(plan.fromBegin, 126), 144 * 4 - 0.01);
    // It still ends its intro with the swap
    EXPECT_NEAR(32 * 4, beatOf(plan.toStart, 126) + plan.leadBeats, 0.01);
}

TEST(DjMixPlanTest, ClubIntroWithoutBassUntilTheSwap) {
    const auto plan = djmix::makePlan(
            clubTrack(126, 180), clubTrack(126, 180), 10, false, false);
    double volume = 0;
    for (int i = 0; i <= 1000; ++i) {
        const double progress = i / 1000.0;
        const auto in = djmix::incomingLevels(plan, progress, false);
        const auto out = djmix::outgoingLevels(plan, progress, false);
        EXPECT_NEAR(1.0, in.low + out.low, 1e-9);
        if (progress * plan.beats < plan.leadBeats) {
            EXPECT_DOUBLE_EQ(0.0, in.low);
            EXPECT_DOUBLE_EQ(1.0, out.volume);
        }
        EXPECT_GE(in.volume, volume - 1e-9);
        volume = in.volume;
    }
    EXPECT_DOUBLE_EQ(1.0, volume);
}

TEST(DjMixPlanTest, KnowsGenresWithShortMixes) {
    const auto isShort = [](const char* genre, const char* location) {
        return djmix::isShortMixGenre(QString(genre), QString(location));
    };
    EXPECT_TRUE(isShort("", "/Music/Funk/a.mp3"));
    EXPECT_TRUE(isShort("Dance", "/Music/Funk/a.mp3"));
    EXPECT_TRUE(isShort("R&B", "/Music/a.mp3"));
    EXPECT_TRUE(isShort("Hip-Hop/Rap", ""));
    EXPECT_TRUE(isShort("Dancehall", ""));
    EXPECT_FALSE(isShort("Blues", "/Music/Deep House/a.mp3"));
    EXPECT_FALSE(isShort("Funky House", "/Music/a.mp3"));
    EXPECT_FALSE(isShort("Trap", "/Music/funk.mp3"));
    EXPECT_FALSE(isShort("", ""));
}

TEST(DjMixPlanTest, PrefersCloseTemposAndKeys) {
    using mixxx::Bpm;
    constexpr auto key = ChromaticKey::A_MINOR;
    const auto cost = [](double bpm, ChromaticKey toKey) {
        return djmix::matchCost(Bpm(120), key, Bpm(bpm), toKey);
    };
    EXPECT_NEAR(0, cost(120, key), 1e-9);
    // C major has the same notes
    EXPECT_LT(cost(120, ChromaticKey::C_MAJOR), cost(120, ChromaticKey::F_SHARP_MAJOR));
    EXPECT_LT(cost(121, key), cost(126, key));
    EXPECT_LT(cost(121, key), cost(120, ChromaticKey::F_SHARP_MAJOR));
    EXPECT_LT(cost(126, ChromaticKey::F_SHARP_MAJOR), djmix::kMaxMatchCost);
    EXPECT_GT(cost(95, key), djmix::kMaxMatchCost);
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

namespace {

void sing(djmix::TrackInfo* pInfo, int beginBeat, int endBeat) {
    pInfo->hasVocals = true;
    const int end = std::min(endBeat, 4 * static_cast<int>(pInfo->bars.size()));
    for (int beat = beginBeat; beat < end; ++beat) {
        pInfo->bars[beat / 4].vocals[beat % 4] = 1.0;
    }
}

djmix::Levels outgoingAtBeat(const djmix::Plan& plan, double beat) {
    return djmix::outgoingLevels(plan, (plan.leadBeats + beat) / plan.beats, false);
}

djmix::Levels incomingAtBeat(const djmix::Plan& plan, double beat) {
    return djmix::incomingLevels(plan, (plan.leadBeats + beat) / plan.beats, false);
}

} // namespace

TEST(DjMixVocalsTest, LetsTheSingerFinish) {
    // Without vocals the swap is 16 beats before the end
    auto from = trackInfo(120, 200);
    const auto to = trackInfo(120, 200);
    const int usual = static_cast<int>(std::lround(
            beatOf(djmix::makePlan(from, to, 16, false, false).fromSwap, 120)));
    // The last line ends 6 beats after it
    sing(&from, 0, usual + 6);
    auto plan = djmix::makePlan(from, to, 16, false, false);
    ASSERT_EQ(djmix::Style::Beatmatched, plan.style);
    EXPECT_TRUE(plan.isSinging);
    const double voiceEnd = usual + 6 - beatOf(plan.fromSwap, 120);
    ASSERT_NEAR(6, voiceEnd, 0.01);
    EXPECT_GT(outgoingAtBeat(plan, voiceEnd - 1.5).mid, 0.9);
    EXPECT_GT(outgoingAtBeat(plan, voiceEnd - 1.5).volume, 0.8);
    EXPECT_LT(outgoingAtBeat(plan, voiceEnd + 2).mid, 0.2);
}

TEST(DjMixVocalsTest, LeavesBetweenTwoLines) {
    auto from = trackInfo(120, 200); // 400 beats
    const auto to = trackInfo(120, 200);
    // Singing until the end, with a pause 32 beats before the usual place
    const int usual = static_cast<int>(std::lround(
            beatOf(djmix::makePlan(from, to, 10, false, false).fromSwap, 120)));
    sing(&from, 0, usual - 32);
    sing(&from, usual - 16, 400);
    const auto plan = djmix::makePlan(from, to, 10, false, false);
    EXPECT_NEAR(usual - 32, beatOf(plan.fromSwap, 120), 0.01);

    // The same without matching tempos
    const auto cut = djmix::makePlan(from, trackInfo(95, 200), 10, false, false);
    ASSERT_EQ(djmix::Style::Cut, cut.style);
    const double swap = beatOf(cut.fromSwap, 120);
    EXPECT_GE(swap, usual - 32 - 0.01);
    EXPECT_LT(swap, usual - 16);
}

TEST(DjMixVocalsTest, FadesEndlessSingingSlowly) {
    auto from = trackInfo(120, 200);
    auto to = trackInfo(120, 200);
    from.key = mixxx::track::io::key::C_MAJOR;
    to.key = mixxx::track::io::key::F_SHARP_MAJOR;
    sing(&from, 0, 400);
    const auto plan = djmix::makePlan(from, to, 16, false, false);
    ASSERT_FALSE(plan.harmonic);
    double previous = 1.0;
    for (double beat = -plan.leadBeats; beat <= plan.beats - plan.leadBeats; ++beat) {
        const auto levels = outgoingAtBeat(plan, beat);
        const double voice = levels.volume * levels.mid;
        EXPECT_GT(voice, previous - 0.25) << beat;
        previous = voice;
        // Clashing melodies are not heard together
        EXPECT_LT(incomingAtBeat(plan, beat).mid + levels.mid, 1.25) << beat;
    }
    EXPECT_NEAR(0, previous, 1e-6);
}

TEST(DjMixVocalsTest, OnlyOneVoice) {
    auto from = trackInfo(120, 200);
    auto to = trackInfo(120, 200);
    sing(&from, 0, 400);
    sing(&to, 16, 400);
    const auto plan = djmix::makePlan(from, to, 16, false, false);
    EXPECT_TRUE(plan.voicesClash);
    EXPECT_EQ(16, plan.leadBeats);
    const double newVoice = 16 - (beatOf(plan.toStart, 120) + plan.leadBeats);
    EXPECT_LT(outgoingAtBeat(plan, newVoice).mid, 0.2);
    EXPECT_GT(incomingAtBeat(plan, newVoice).mid, 0.9);
}

TEST(DjMixVocalsTest, GoesFromLineToLine) {
    auto from = trackInfo(95, 200);
    auto to = trackInfo(95, 200);
    // Rap from the first beat to the last
    sing(&from, 0, 400);
    sing(&to, 0, 400);
    const auto plan = djmix::makePlan(from, to, 10, false, false);
    EXPECT_EQ(4, plan.leadBeats);
    EXPECT_NEAR(0, plan.toStart.value(), 1);
    // The new track starts with a phrase, then it only takes a bar
    EXPECT_NEAR(0, std::remainder(beatOf(plan.fromBegin, 95), 16), 0.01);
    EXPECT_GT(outgoingAtBeat(plan, -4).mid, 0.9);
    EXPECT_LT(outgoingAtBeat(plan, 0).mid, 0.2);
    EXPECT_GT(incomingAtBeat(plan, 0).mid, 0.9);

    // The plan stays the same after the track has been moved to its start
    to.position = plan.toStart;
    EXPECT_EQ(plan.fromSwap, djmix::makePlan(from, to, 10, false, true).fromSwap);
}

TEST(DjMixVocalsTest, MeasuresEachBeat) {
    const auto pTrack = Track::newTemporary();
    pTrack->setAudioProperties(mixxx::audio::ChannelCount::stereo(),
            kSampleRate,
            mixxx::audio::Bitrate(),
            mixxx::Duration::fromSeconds(60));
    auto info = trackInfo(120, 60);
    EXPECT_FALSE(djmix::measureVocals(*pTrack, &info.bars));
    // Seconds 10 to 20
    QByteArray values(60 * mixxx::Vocals::kValuesPerSecond, '\0');
    std::fill_n(values.begin() + 50, 50, static_cast<char>(255));
    pTrack->setVocals(std::make_shared<mixxx::Vocals>(values));
    ASSERT_TRUE(djmix::measureVocals(*pTrack, &info.bars));
    for (int beat = 0; beat < 120; ++beat) {
        EXPECT_NEAR(beat >= 20 && beat < 40 ? 1.0 : 0.0,
                info.bars[beat / 4].vocals[beat % 4],
                0.01)
                << beat;
    }
}

TEST(DjMixVocalsTest, AlwaysHasBass) {
    const auto setBass = [](djmix::TrackInfo* pInfo, int beginBeat, int endBeat, double level) {
        for (int beat = beginBeat; beat < endBeat; ++beat) {
            pInfo->bars[beat / 4].bass[beat % 4] = level;
        }
    };
    const auto expectBass = [](const djmix::Plan& plan) {
        for (double beat = -plan.leadBeats; beat <= plan.beats - plan.leadBeats; beat += 0.25) {
            const auto out = outgoingAtBeat(plan, beat);
            EXPECT_NEAR(1.0, out.low + incomingAtBeat(plan, beat).low, 1e-9) << beat;
            if (out.low > 0.5) {
                EXPECT_GT(out.volume, 0.9) << beat;
            }
        }
    };
    auto from = trackInfo(120, 200);
    auto to = trackInfo(120, 200);
    from.hasVocals = true;
    to.hasVocals = true;
    const auto usual = djmix::makePlan(from, to, 16, false, false);
    ASSERT_EQ(16, usual.leadBeats);
    ASSERT_EQ(32, usual.beats);
    EXPECT_EQ(0, usual.bassSwap);
    const int swap = static_cast<int>(std::lround(beatOf(usual.fromSwap, 120)));

    // The bass of the new track comes two bars late
    auto late = to;
    setBass(&late, 0, 24, -20);
    auto plan = djmix::makePlan(from, late, 16, false, false);
    EXPECT_EQ(8, plan.bassSwap);
    expectBass(plan);

    // Nothing can be done if it doesn't come during the mix
    setBass(&late, 0, 60, -20);
    EXPECT_EQ(0, djmix::makePlan(from, late, 16, false, false).bassSwap);

    // The old track loses its bass a bar early
    setBass(&from, swap - 4, swap, -20);
    plan = djmix::makePlan(from, to, 16, false, false);
    EXPECT_EQ(-4, plan.bassSwap);
    expectBass(plan);
}

TEST(DjMixVocalsTest, BassFollowsTheMelody) {
    auto from = trackInfo(120, 200);
    auto to = trackInfo(120, 200);
    sing(&from, 0, 400);
    // The new singer begins a bar before the swap
    sing(&to, 12, 400);
    const auto plan = djmix::makePlan(from, to, 16, false, false);
    ASSERT_EQ(16, plan.leadBeats);
    ASSERT_LT(plan.handoverEnd, -2);
    EXPECT_EQ(-4, plan.bassSwap);
}

TEST(DjMixVocalsTest, StoresTheBass) {
    const QByteArray values(20, static_cast<char>(255));
    QByteArray bass(20, mixxx::Vocals::encodeBass(0.01));
    bass[10] = mixxx::Vocals::encodeBass(0);
    const auto pVocals = mixxx::Vocals::fromByteArray(
            mixxx::Vocals(values, bass).toByteArray());
    EXPECT_EQ(values, pVocals->values());
    EXPECT_NEAR(1.0, pVocals->average(0, 4), 1e-9);
    EXPECT_NEAR(0.01, pVocals->bassEnergy(0, 2), 0.001);
    EXPECT_NEAR(0, pVocals->bassEnergy(2, 2.2), 1e-6);
    EXPECT_NEAR(0.005, pVocals->bassEnergy(1.8, 2.2), 0.001);
}

TEST(DjMixLevelsTest, NeverTwoBassesOrVocals) {
    djmix::Plan plan;
    plan.style = djmix::Style::Beatmatched;
    plan.beats = 32;
    plan.leadBeats = 16;
    for (int i = 0; i <= 2000; ++i) {
        plan.isBreak = i > 1000;
        const double progress = i % 1001 / 1000.0;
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
        connectTrackSource();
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

    /// The queue shows the tempo and key of its tracks
    void connectTrackSource() {
        TrackCollection* pCollection = m_pTrackCollectionManager->internalCollection();
        QStringList columns = {LIBRARYTABLE_ID,
                LIBRARYTABLE_PLAYED,
                LIBRARYTABLE_TIMESPLAYED,
                LIBRARYTABLE_ARTIST,
                LIBRARYTABLE_TITLE,
                LIBRARYTABLE_KEY,
                LIBRARYTABLE_KEY_ID,
                LIBRARYTABLE_BPM,
                LIBRARYTABLE_BPM_LOCK,
                TRACKLOCATIONSTABLE_LOCATION,
                TRACKLOCATIONSTABLE_FSDELETED};
        QStringList qualifiedColumns;
        for (const QString& column : columns) {
            qualifiedColumns.append(mixxx::trackschema::tableForColumn(column) +
                    QLatin1Char('.') + column);
        }
        const QString view = QStringLiteral("library_cache_view");
        QSqlQuery query(pCollection->database());
        ASSERT_TRUE(query.exec(QStringLiteral(
                "CREATE TEMPORARY VIEW IF NOT EXISTS %1 AS SELECT %2 FROM library "
                "INNER JOIN track_locations ON library.location = track_locations.id")
                                       .arg(view, qualifiedColumns.join(','))));
        pCollection->connectTrackSource(QSharedPointer<BaseTrackCache>(
                new BaseTrackCache(pCollection,
                        view,
                        LIBRARYTABLE_ID,
                        std::move(columns),
                        {LIBRARYTABLE_TITLE},
                        true)));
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
                mixxx::Beats::fromBeatPositions(
                        kSampleRate, beats, QStringLiteral("bars=1"))));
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
    config()->setValue(ConfigKey(QStringLiteral("[Auto DJ]"), QStringLiteral("SmartOrder")), false);
    queueTrack("a", steadyBeats(124, 80));
    queueTrack("b", steadyBeats(120, 160));
    queueTrack("c", steadyBeats(122, 80));
    ASSERT_EQ(AutoDJProcessor::ADJ_OK, m_pProcessor->toggleAutoDJ(true));

    // The next track is waiting with the right tempo
    ASSERT_TRUE(runUntil(
            [] { return control(m_sGroup2, "rate_ratio") != 1.0; }, 10));
    EXPECT_NEAR(124.0 / 120, control(m_sGroup2, "rate_ratio"), 0.001);
    EXPECT_EQ(0.0, control(m_sGroup2, "play"));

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
            [] { return control(m_sGroup2, "rate_ratio") == 1.0; }, 30));
    EXPECT_FALSE(isFading());
    for (const QString& group : {m_sGroup1, m_sGroup2}) {
        EXPECT_DOUBLE_EQ(1.0, control(group, "volume"));
        EXPECT_DOUBLE_EQ(0.0, control(group, "sync_enabled"));
    }
    EXPECT_DOUBLE_EQ(0.0, control(m_sGroup2, "keylock"));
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

TEST_F(DjMixEngineTest, DistantTemposMeetHalfway) {
    queueTrack("a", steadyBeats(114, 120));
    queueTrack("b", steadyBeats(122, 160));
    queueTrack("c", steadyBeats(122, 80));
    ASSERT_EQ(AutoDJProcessor::ADJ_OK, m_pProcessor->toggleAutoDJ(true));
    ASSERT_TRUE(runUntil([this] { return isFading(); }, 60));
    const double tempo = std::sqrt(114.0 * 122.0);
    EXPECT_NEAR(tempo / 114, control(m_sGroup1, "rate_ratio"), 0.002);
    EXPECT_NEAR(tempo / 122, control(m_sGroup2, "rate_ratio"), 0.002);
    ASSERT_TRUE(runUntil([this] { return !isFading(); }, 60));
    const auto offsets = beatOffsets();
    EXPECT_GE(offsets.size(), 12u);
    for (const double offset : offsets) {
        EXPECT_NEAR(0, offset, 0.010);
    }
    ASSERT_TRUE(runUntil(
            [] { return control(m_sGroup2, "rate_ratio") == 1.0; }, 30));
    EXPECT_DOUBLE_EQ(1.0, control(m_sGroup1, "rate_ratio"));
}

TEST_F(DjMixEngineTest, SkippingTheBeginStillMixesOnTheBar) {
    queueTrack("a", steadyBeats(120, 160));
    queueTrack("b", steadyBeats(118, 160));
    ASSERT_EQ(AutoDJProcessor::ADJ_OK, m_pProcessor->toggleAutoDJ(true));
    runUntil([] { return false; }, 3);
    // Beat 142.6, too late for the 32 beats of a full transition
    ControlObject::set(ConfigKey(m_sGroup1, "playposition"), 142.6 / 159);
    ASSERT_TRUE(runUntil([this] { return isFading(); }, 5));
    const double beat = control(m_sGroup1, "playposition") * 159;
    EXPECT_NEAR(0, std::remainder(beat, 4.0), 0.2);
    ASSERT_TRUE(runUntil([this] { return !isFading(); }, 12));
    const auto offsets = beatOffsets();
    EXPECT_GE(offsets.size(), 6u);
    for (const double offset : offsets) {
        EXPECT_NEAR(0, offset, 0.010);
    }
}

TEST_F(DjMixEngineTest, FadeNowWaitsForBeats) {
    queueTrack("a", steadyBeats(120, 120));
    queueTrack("b", steadyBeats(118, 160));
    const auto pBeats = m_tracks[1]->getBeats();
    // Like a track that only has a BPM in its file tags
    m_tracks[1]->trySetBeats(mixxx::Beats::fromConstTempo(
            kSampleRate, mixxx::audio::kStartFramePos, mixxx::Bpm(118)));
    ASSERT_EQ(AutoDJProcessor::ADJ_OK, m_pProcessor->toggleAutoDJ(true));
    runUntil([] { return false; }, 3);
    m_pProcessor->fadeNow();
    runUntil([] { return false; }, 5);
    EXPECT_FALSE(isFading());

    m_tracks[1]->trySetBeats(pBeats);
    // Other results of the analysis must not delay it
    ControlObject::set(ConfigKey(m_sGroup2, "intro_start_position"), 100.0);
    ASSERT_TRUE(runUntil([this] { return isFading(); }, 5));
    ASSERT_TRUE(runUntil([this] { return !isFading(); }, 60));
    const auto offsets = beatOffsets();
    EXPECT_GE(offsets.size(), 8u);
    for (const double offset : offsets) {
        EXPECT_NEAR(0, offset, 0.010);
    }
}

TEST_F(DjMixEngineTest, UsesBeatsFoundAfterLoading) {
    queueTrack("a", steadyBeats(120, 120));
    queueTrack("b", steadyBeats(117, 160));
    const auto pBeats = m_tracks[1]->getBeats();
    m_tracks[1]->trySetBeats(nullptr);
    ASSERT_EQ(AutoDJProcessor::ADJ_OK, m_pProcessor->toggleAutoDJ(true));
    runUntil([] { return false; }, 5);
    EXPECT_DOUBLE_EQ(1.0, control(m_sGroup2, "rate_ratio"));
    // Bars start with the third beat
    m_tracks[1]->trySetBeats(mixxx::Beats::fromConstTempo(kSampleRate,
            FramePos(std::round(2 * 60.0 / 117 * kSampleRate)),
            mixxx::Bpm(117),
            QStringLiteral("bars=1")));
    runUntil([] { return false; }, 1);
    EXPECT_NEAR(120.0 / 117, control(m_sGroup2, "rate_ratio"), 0.001);
    EXPECT_NEAR(2.0 / 160, control(m_sGroup2, "playposition"), 0.001);
}

TEST_F(DjMixEngineTest, ChoosesTheTrackThatFitsBest) {
    queueTrack("a", steadyBeats(120, 200));
    queueTrack("b", steadyBeats(92, 160));
    queueTrack("c", steadyBeats(119, 160));
    queueTrack("d", steadyBeats(119, 160));
    m_tracks[0]->setKey(ChromaticKey::C_MAJOR, mixxx::track::io::key::USER);
    m_tracks[2]->setKey(ChromaticKey::F_SHARP_MAJOR, mixxx::track::io::key::USER);
    m_tracks[3]->setKey(ChromaticKey::G_MAJOR, mixxx::track::io::key::USER);
    for (const TrackPointer& pTrack : m_tracks) {
        m_pTrackCollectionManager->saveTrack(pTrack);
    }
    m_pProcessor->getTableModel()->select();
    ASSERT_EQ(AutoDJProcessor::ADJ_OK, m_pProcessor->toggleAutoDJ(true));
    ASSERT_TRUE(runUntil(
            [this] { return m_players.getDeckBase(1)->getLoadedTrack() != nullptr; }, 5));
    EXPECT_EQ(m_tracks[3], m_players.getDeckBase(1)->getLoadedTrack());

    // The user decides
    auto* pModel = m_pProcessor->getTableModel();
    for (int row = 0; row < pModel->rowCount(); ++row) {
        if (pModel->getTrackId(pModel->index(row, 0)) == m_tracks[1]->getId()) {
            pModel->moveTrack(pModel->index(row, 0), pModel->index(0, 0));
            break;
        }
    }
    ASSERT_TRUE(runUntil(
            [this] {
                return m_players.getDeckBase(1)->getLoadedTrack() == m_tracks[1];
            },
            5));
}
