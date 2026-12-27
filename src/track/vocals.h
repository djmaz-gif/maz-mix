#pragma once

#include <QByteArray>
#include <algorithm>
#include <cmath>
#include <memory>

namespace mixxx {

/// Where somebody is singing or rapping in a track, and how loud its bass is
class Vocals {
  public:
    static constexpr int kValuesPerSecond = 5;

    /// The bass is stored in steps of half a decibel
    static constexpr double kBassStepsPerDecibel = 2;
    static constexpr double kMinBassDecibels = -100;

    /// @param values probabilities, 0..255
    /// @param bass levels from encodeBass(), as many as probabilities or none
    explicit Vocals(QByteArray values, QByteArray bass = {})
            : m_values(std::move(values)),
              m_bass(std::move(bass)) {
    }

    /// The opposite of toByteArray()
    static std::shared_ptr<const Vocals> fromByteArray(const QByteArray& data) {
        const auto count = data.size() / 2;
        return std::make_shared<Vocals>(data.left(count), data.mid(count));
    }

    QByteArray toByteArray() const {
        return m_values + m_bass;
    }

    static char encodeBass(double energy) {
        const double decibels = 10 * std::log10(energy + 1e-12);
        return static_cast<char>(static_cast<quint8>(std::clamp(
                std::lround((decibels - kMinBassDecibels) * kBassStepsPerDecibel), 0L, 255L)));
    }

    const QByteArray& values() const {
        return m_values;
    }

    bool hasBass() const {
        return !m_bass.isEmpty();
    }

    /// Average energy of the lowest frequencies between two positions
    double bassEnergy(double beginSeconds, double endSeconds) const {
        return averageOf(m_bass, beginSeconds, endSeconds, [](quint8 value) {
            return std::pow(10, (value / kBassStepsPerDecibel + kMinBassDecibels) / 10);
        });
    }

    /// Average probability between two positions, 0..1
    double average(double beginSeconds, double endSeconds) const {
        return averageOf(m_values, beginSeconds, endSeconds, [](quint8 value) {
            return value / 255.0;
        });
    }

  private:
    template<typename Convert>
    static double averageOf(const QByteArray& values,
            double beginSeconds,
            double endSeconds,
            Convert convert) {
        const auto size = static_cast<double>(values.size());
        const double begin = std::clamp(beginSeconds * kValuesPerSecond, 0.0, size);
        const double end = std::clamp(endSeconds * kValuesPerSecond, 0.0, size);
        if (end <= begin) {
            return 0;
        }
        double sum = 0;
        for (auto i = static_cast<qsizetype>(begin); i < end; ++i) {
            const double overlap = std::min(end, i + 1.0) - std::max(begin, i + 0.0);
            sum += overlap * convert(static_cast<quint8>(values[i]));
        }
        return sum / (end - begin);
    }

    const QByteArray m_values;
    const QByteArray m_bass;
};

using VocalsPointer = std::shared_ptr<const Vocals>;

} // namespace mixxx
