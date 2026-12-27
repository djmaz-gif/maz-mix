#include "analyzer/plugins/analyzermazbeats.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <numbers>
#include <vector>

namespace {

constexpr double kEnvelopeStep = 64.0 / mixxx::BeatThis::kSampleRate;

struct Predictions {
    std::vector<float> beats;
    std::vector<float> downbeats;
    std::vector<float> envelope;
    std::vector<float> bass;
};

/// What the network would say about a track with a hit on each beat
Predictions predictions(const std::vector<double>& beats, const std::vector<int>& bars) {
    const double duration = beats.back() + 1;
    Predictions result;
    result.beats.assign(static_cast<int>(duration * mixxx::BeatThis::kFps), -5.0f);
    result.downbeats = result.beats;
    result.envelope.assign(static_cast<int>(duration / kEnvelopeStep), -10.0f);
    for (const double beat : beats) {
        result.beats[static_cast<int>(std::round(beat * mixxx::BeatThis::kFps))] = 5.0f;
        const int begin = static_cast<int>(std::round(beat / kEnvelopeStep));
        for (int i = 0; i < 30; ++i) {
            result.envelope[begin + i] = -2.0f - 0.2f * i;
        }
    }
    for (const int bar : bars) {
        result.downbeats[static_cast<int>(
                std::round(beats[bar] * mixxx::BeatThis::kFps))] = 5.0f;
    }
    return result;
}

mixxx::TrackedBeats track(const Predictions& input) {
    return mixxx::trackBeats(input.beats, input.downbeats, input.envelope, input.bass, kEnvelopeStep);
}

} // namespace

TEST(AnalyzerMazBeatsTest, ConstantTempo) {
    std::vector<double> beats;
    std::vector<int> bars;
    for (int i = 0; i < 200; ++i) {
        beats.push_back(0.3 + i * 60 / 117.3);
        if (i % 4 == 2) {
            bars.push_back(i);
        }
    }
    const auto result = track(predictions(beats, bars));
    EXPECT_TRUE(result.constantTempo);
    ASSERT_EQ(beats.size(), result.beats.size());
    for (size_t i = 0; i < beats.size(); ++i) {
        EXPECT_NEAR(beats[i], result.beats[i], 0.006);
    }
    EXPECT_EQ(bars, result.bars);
}

TEST(AnalyzerMazBeatsTest, CountsBackThroughBreak) {
    std::vector<double> beats;
    std::vector<int> bars;
    // The network has no idea during the first 32 beats
    for (int i = 0; i < 12; ++i) {
        beats.push_back(0.4 + i * 1.3 + (i % 3) * 0.25);
        if (i % 2 == 0) {
            bars.push_back(i);
        }
    }
    const int unsteady = static_cast<int>(beats.size());
    for (int i = 32; i < 200; ++i) {
        beats.push_back(0.1 + i * 0.55);
        if (i % 4 == 0) {
            bars.push_back(unsteady + i - 32);
        }
    }
    const auto result = track(predictions(beats, bars));
    ASSERT_EQ(200u, result.beats.size());
    for (int i = 0; i < 200; ++i) {
        EXPECT_NEAR(0.1 + i * 0.55, result.beats[i], 0.015);
    }
    ASSERT_EQ(50u, result.bars.size());
    EXPECT_EQ(0, result.bars.front());
}

TEST(AnalyzerMazBeatsTest, DrummerWithShortBar) {
    std::vector<double> beats;
    std::vector<int> bars;
    double second = 0.2;
    for (int i = 0; i < 300; ++i) {
        beats.push_back(second);
        second += 60 / (110 + 4 * std::sin(i / 40.0));
        // The bar at beat 120 has only 2 beats
        if (i <= 120 ? i % 4 == 0 : i % 4 == 2) {
            bars.push_back(i);
        }
    }
    auto input = predictions(beats, bars);
    // Some wrong and missing downbeats
    std::swap(input.downbeats[50 * 2], input.downbeats[50 * 2 + 1]);
    const auto result = track(input);
    EXPECT_FALSE(result.constantTempo);
    ASSERT_EQ(beats.size(), result.beats.size());
    for (size_t i = 0; i < beats.size(); ++i) {
        EXPECT_NEAR(beats[i], result.beats[i], 0.012);
    }
    EXPECT_EQ(bars, result.bars);
}

TEST(AnalyzerMazBeatsTest, IgnoresOffbeatsInBreak) {
    std::vector<double> beats;
    std::vector<int> bars;
    for (int i = 0; i < 200; ++i) {
        beats.push_back(0.2 + i * 0.57 + (i >= 80 && i < 112 ? 0.285 : 0));
        if (i % 4 == 0) {
            bars.push_back(i);
        }
    }
    const auto result = track(predictions(beats, bars));
    ASSERT_EQ(200u, result.beats.size());
    for (int i = 0; i < 200; ++i) {
        EXPECT_NEAR(0.2 + i * 0.57, result.beats[i], 0.015);
    }
    EXPECT_EQ(50u, result.bars.size());
}

TEST(AnalyzerMazBeatsTest, NoBeats) {
    EXPECT_TRUE(track(predictions({1.0, 2.0, 3.0}, {0})).beats.empty());
}

TEST(AnalyzerMazBeatsTest, FindsBeatsOfDrums) {
    constexpr int kRate = 48000;
    constexpr double kBpm = 105;
    constexpr double kFirstBeat = 0.4;
    std::vector<CSAMPLE> samples(kRate * 40 * 2, 0.0f);
    quint32 noise = 1;
    for (int beat = 0; beat < 68; ++beat) {
        const int begin = static_cast<int>((kFirstBeat + beat * 60 / kBpm) * kRate);
        for (int i = 0; i < kRate / 5; ++i) {
            const double t = static_cast<double>(i) / kRate;
            noise = noise * 1664525 + 1013904223;
            const double hiss = (noise >> 16) / 32768.0 - 1.0;
            double value = 0.05 * hiss * std::exp(-t * 60);
            if (beat % 2 == 0) {
                value += 0.6 * std::sin(2 * std::numbers::pi * (55 * t + 2 * (1 - std::exp(-t * 40)))) *
                        std::exp(-t * 12);
            } else {
                value += 0.3 * hiss * std::exp(-t * 20);
            }
            if (beat % 4 == 0) {
                value += 0.2 * std::sin(2 * std::numbers::pi * 110 * t) * std::exp(-t * 4);
            }
            samples[2 * (begin + i)] += static_cast<CSAMPLE>(value);
            samples[2 * (begin + i) + 1] += static_cast<CSAMPLE>(value);
        }
    }
    mixxx::AnalyzerMazBeats analyzer;
    ASSERT_TRUE(analyzer.initialize(mixxx::audio::SampleRate(kRate)));
    constexpr int kChunk = 8192;
    for (size_t i = 0; i < samples.size(); i += kChunk) {
        analyzer.processSamples(&samples[i], std::min<SINT>(kChunk, samples.size() - i));
    }
    ASSERT_TRUE(analyzer.finalize());
    const auto pBeats = analyzer.makeBeats(QStringLiteral("bars=1"));
    ASSERT_TRUE(pBeats);
    const double seconds = 20.0;
    EXPECT_NEAR(kBpm,
            pBeats->getBpmAroundPosition(mixxx::audio::FramePos(seconds * kRate), 8).value(),
            0.2);
    const double beat = pBeats->findClosestBeat(mixxx::audio::FramePos(
                                                        (kFirstBeat + 32 * 60 / kBpm) * kRate))
                                .value() /
            kRate;
    EXPECT_NEAR(kFirstBeat + 32 * 60 / kBpm, beat, 0.015);
    // Nobody is singing
    const auto pVocals = analyzer.getVocals();
    ASSERT_TRUE(pVocals);
    EXPECT_NEAR(40 * mixxx::Vocals::kValuesPerSecond, pVocals->values().size(), 1);
    EXPECT_LT(pVocals->average(0, 40), 0.3);
    // The kick is much louder than the silence before it
    ASSERT_TRUE(pVocals->hasBass());
    EXPECT_GT(pVocals->bassEnergy(10, 20), 100 * pVocals->bassEnergy(0, 0.2));
}

TEST(AnalyzerMazBeatsTest, BelievesTheKickAfterBreak) {
    // The music continues half a beat too late after the break
    std::vector<double> beats;
    std::vector<int> bars;
    for (int i = 0; i < 224; ++i) {
        beats.push_back(0.4 + (i < 120 ? i : i + 4.5) * 0.53);
        if (i % 4 == 0) {
            bars.push_back(i);
        }
    }
    Predictions input = predictions(beats, bars);
    input.bass.assign(input.envelope.size(), 0.01f);
    for (const double beat : beats) {
        const int begin = static_cast<int>(std::round(beat / kEnvelopeStep));
        std::fill_n(input.bass.begin() + begin, 30, 0.2f);
    }
    const auto result = track(input);
    for (const double beat : beats) {
        const auto next = std::lower_bound(
                result.beats.begin(), result.beats.end(), beat - 0.02);
        ASSERT_NE(result.beats.end(), next);
        EXPECT_NEAR(beat, *next, 0.012);
    }
}

TEST(AnalyzerMazBeatsTest, MachineKeepsItsTempoInBreaks) {
    // 128 BPM. During the break, the network follows a melody that is off the
    // beat, and it gets the bars wrong.
    std::vector<double> beats;
    std::vector<int> bars;
    for (int i = 0; i < 640; ++i) {
        const bool isBreak = i >= 256 && i < 320;
        beats.push_back(0.35 + i * 60.0 / 128 + (isBreak ? 0.1 : 0));
        if (i % 4 == (isBreak ? 2 : 0)) {
            bars.push_back(i);
        }
    }
    const auto result = track(predictions(beats, bars));
    EXPECT_TRUE(result.constantTempo);
    ASSERT_EQ(640u, result.beats.size());
    for (int i = 0; i < 640; ++i) {
        EXPECT_NEAR(0.35 + i * 60.0 / 128, result.beats[i], 0.01);
    }
    ASSERT_EQ(160u, result.bars.size());
    for (int i = 0; i < 160; ++i) {
        EXPECT_EQ(4 * i, result.bars[i]);
    }
}

TEST(AnalyzerMazBeatsTest, DoesNotRoundTempoOfVinylRip) {
    // Close to 125 BPM, but not close enough for 7 minutes
    constexpr double kLength = 60.0 / 124.985;
    std::vector<double> beats;
    std::vector<int> bars;
    for (int i = 0; i < 900; ++i) {
        beats.push_back(0.2 + i * kLength);
        if (i % 4 == 0) {
            bars.push_back(i);
        }
    }
    const auto result = track(predictions(beats, bars));
    EXPECT_TRUE(result.constantTempo);
    ASSERT_EQ(900u, result.beats.size());
    for (int i = 0; i < 900; ++i) {
        EXPECT_NEAR(beats[i], result.beats[i], 0.006);
    }
}

TEST(AnalyzerMazBeatsTest, FollowsTempoChangeForDjs) {
    // Like "Transition 125-100 BPM"
    std::vector<double> beats;
    std::vector<int> bars;
    double position = 0.3;
    for (int i = 0; i < 400; ++i) {
        beats.push_back(position);
        position += 60.0 / (i < 128 ? 125 : 100);
        if (i % 4 == 0) {
            bars.push_back(i);
        }
    }
    const auto result = track(predictions(beats, bars));
    EXPECT_FALSE(result.constantTempo);
    ASSERT_EQ(beats.size(), result.beats.size());
    for (size_t i = 0; i < beats.size(); ++i) {
        EXPECT_NEAR(beats[i], result.beats[i], 0.03) << i;
    }
    EXPECT_EQ(bars, result.bars);
}

TEST(AnalyzerMazBeatsTest, IntroAndOutroWithOtherTempo) {
    // An extended version: 100.68 BPM, but the added parts have 100 BPM
    std::vector<double> beats;
    std::vector<int> bars;
    double position = 0.3;
    for (int i = 0; i < 400; ++i) {
        beats.push_back(position);
        position += 60.0 / (i < 32 || i >= 360 ? 100 : 100.68);
        if (i % 4 == 0) {
            bars.push_back(i);
        }
    }
    const auto result = track(predictions(beats, bars));
    ASSERT_EQ(beats.size(), result.beats.size());
    for (size_t i = 0; i < beats.size(); ++i) {
        EXPECT_NEAR(beats[i], result.beats[i], 0.015) << i;
    }
    EXPECT_EQ(bars, result.bars);
}
