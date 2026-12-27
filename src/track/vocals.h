#pragma once

#include <QByteArray>
#include <algorithm>
#include <cmath>
#include <memory>

namespace mixxx {

/// Where somebody is singing or rapping in a track
class Vocals {
  public:
    static constexpr int kValuesPerSecond = 5;

    /// @param values probabilities, 0..255
    explicit Vocals(QByteArray values)
            : m_values(std::move(values)) {
    }

    const QByteArray& values() const {
        return m_values;
    }

    /// Average probability between two positions, 0..1
    double average(double beginSeconds, double endSeconds) const {
        const auto size = static_cast<double>(m_values.size());
        const double begin = std::clamp(beginSeconds * kValuesPerSecond, 0.0, size);
        const double end = std::clamp(endSeconds * kValuesPerSecond, 0.0, size);
        if (end <= begin) {
            return 0;
        }
        double sum = 0;
        for (auto i = static_cast<qsizetype>(begin); i < end; ++i) {
            const double overlap = std::min(end, i + 1.0) - std::max(begin, i + 0.0);
            sum += overlap * static_cast<quint8>(m_values[i]);
        }
        return sum / (end - begin) / 255;
    }

  private:
    const QByteArray m_values;
};

using VocalsPointer = std::shared_ptr<const Vocals>;

} // namespace mixxx
