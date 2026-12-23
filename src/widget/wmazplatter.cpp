#include "widget/wmazplatter.h"

#include <QEvent>
#include <QLinearGradient>
#include <QLocale>
#include <QPainter>
#include <algorithm>
#include <cmath>

#include "control/controlproxy.h"
#include "moc_wmazplatter.cpp"
#include "skin/legacy/skincontext.h"
#include "util/fpclassify.h"
#include "waveform/visualplayposition.h"
#include "waveform/vsyncthread.h"

namespace {
constexpr double kDefaultRotationsPerSecond = 100.0 / 3.0 / 60.0;

QColor colorFromNode(const SkinContext& context,
        const QDomNode& node,
        const QString& name,
        const QColor& fallback) {
    const QColor color(context.selectString(node, name));
    return color.isValid() ? color : fallback;
}
} // namespace

WMazPlatter::WMazPlatter(QWidget* pParent, const QString& group)
        : QWidget(pParent),
          WBaseWidget(this),
          m_group(group),
          m_pVisualPlayPos(VisualPlayPosition::getVisualPlayPosition(group)),
          m_trackSamples(group, QStringLiteral("track_samples")),
          m_trackSampleRate(group, QStringLiteral("track_samplerate")),
          m_pBpm(make_parented<ControlProxy>(group, QStringLiteral("visual_bpm"), this)),
          m_pRateRatio(make_parented<ControlProxy>(group, QStringLiteral("rate_ratio"), this)),
          m_pTrackLoaded(make_parented<ControlProxy>(
                  group, QStringLiteral("track_loaded"), this)),
          m_pVinylSpeed(make_parented<ControlProxy>(group,
                  QStringLiteral("vinylcontrol_speed_type"),
                  this,
                  ControlFlag::AllowMissingOrInvalid)),
          m_playPos(0.0),
          m_angle(0.0),
          m_rotationsPerSecond(kDefaultRotationsPerSecond) {
    const auto repaintOnChange = [this](double) { update(); };
    m_pBpm->connectValueChanged(this, repaintOnChange);
    m_pRateRatio->connectValueChanged(this, repaintOnChange);
    m_pTrackLoaded->connectValueChanged(this, repaintOnChange);
    m_pVinylSpeed->connectValueChanged(this, &WMazPlatter::slotVinylSpeedChanged);
    slotVinylSpeedChanged(m_pVinylSpeed->get());
}

void WMazPlatter::setup(const QDomNode& node, const SkinContext& context) {
    m_startColor = colorFromNode(
            context, node, QStringLiteral("StartColor"), QColor(0xFF, 0x14, 0x78));
    m_endColor = colorFromNode(
            context, node, QStringLiteral("EndColor"), QColor(0xFF, 0x7A, 0x00));
    m_markerColor = colorFromNode(
            context, node, QStringLiteral("MarkerColor"), m_startColor);
    m_discColor = colorFromNode(
            context, node, QStringLiteral("DiscColor"), QColor(0x08, 0x0B, 0x13));
    m_ringColor = colorFromNode(
            context, node, QStringLiteral("RingColor"), QColor(0x28, 0x31, 0x4A));
    m_textColor = colorFromNode(
            context, node, QStringLiteral("TextColor"), QColor(0xF4, 0xF5, 0xF8));
    m_mutedColor = colorFromNode(
            context, node, QStringLiteral("MutedColor"), QColor(0x9A, 0xA3, 0xB5));
}

void WMazPlatter::slotVinylSpeedChanged(double rpm) {
    m_rotationsPerSecond = rpm > 0.0 ? rpm / 60.0 : kDefaultRotationsPerSecond;
}

void WMazPlatter::slotRender(VSyncThread* pVSyncThread) {
    if (!isVisible() || !pVSyncThread || m_pVisualPlayPos.isNull()) {
        return;
    }
    double playPos = 0.0;
    double slipPos = 0.0;
    m_pVisualPlayPos->getPlaySlipAtNextVSync(pVSyncThread, &playPos, &slipPos);
    if (!util_isfinite(playPos) || playPos == m_playPos) {
        return;
    }
    m_playPos = playPos;
    const double sampleRate = m_trackSampleRate.get();
    if (sampleRate > 0.0) {
        const double seconds = playPos * m_trackSamples.get() / 2.0 / sampleRate;
        m_angle = std::fmod(360.0 * m_rotationsPerSecond * seconds, 360.0);
    }
    update();
}

void WMazPlatter::paintEvent(QPaintEvent* pEvent) {
    Q_UNUSED(pEvent);
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);

    const double side = std::min(width(), height());
    const double unit = side / 178.0;
    const bool loaded = m_pTrackLoaded->toBool();
    painter.translate(width() / 2.0, height() / 2.0);

    const double ringRadius = 82.0 * unit;
    const QRectF ring(-ringRadius, -ringRadius, 2 * ringRadius, 2 * ringRadius);

    painter.setPen(Qt::NoPen);
    painter.setBrush(m_discColor);
    painter.drawEllipse(QPointF(0, 0), 76.0 * unit, 76.0 * unit);

    painter.setBrush(Qt::NoBrush);
    painter.setPen(QPen(m_ringColor, 7.0 * unit, Qt::SolidLine, Qt::FlatCap));
    painter.drawEllipse(ring);

    if (loaded) {
        QLinearGradient gradient(ring.topLeft(), ring.bottomRight());
        gradient.setColorAt(0.0, m_startColor);
        gradient.setColorAt(1.0, m_endColor);
        painter.setPen(QPen(QBrush(gradient), 7.0 * unit, Qt::SolidLine, Qt::FlatCap));
        const double progress = std::clamp(m_playPos, 0.0, 1.0);
        painter.drawArc(ring, 90 * 16, -static_cast<int>(std::lround(progress * 360 * 16)));

        painter.save();
        painter.rotate(m_angle);
        painter.setPen(QPen(m_markerColor, 6.0 * unit, Qt::SolidLine, Qt::RoundCap));
        painter.drawLine(QPointF(0, -72.0 * unit), QPointF(0, -56.0 * unit));
        painter.restore();
    }

    const auto drawLine = [&](const QString& text,
                                  const QColor& color,
                                  double top,
                                  double boxHeight,
                                  double pixelSize,
                                  QFont::Weight weight) {
        QFont textFont = font();
        textFont.setPixelSize(std::max(1, static_cast<int>(std::lround(pixelSize * unit))));
        textFont.setWeight(weight);
        painter.setFont(textFont);
        painter.setPen(color);
        painter.drawText(QRectF(-70.0 * unit, top * unit, 140.0 * unit, boxHeight * unit),
                Qt::AlignCenter,
                text);
    };
    const QLocale french(QLocale::French, QLocale::France);
    drawLine(QStringLiteral("BPM"), m_mutedColor, -45, 18, 13, QFont::DemiBold);
    drawLine(loaded ? french.toString(m_pBpm->get(), 'f', 1) : QStringLiteral("–"),
            m_textColor,
            -28,
            50,
            46,
            QFont::Bold);
    if (loaded) {
        const double percent = (m_pRateRatio->get() - 1.0) * 100.0;
        const QString sign = percent > 0.0 ? QStringLiteral("+") : QString();
        drawLine(sign + french.toString(percent, 'f', 1) + QStringLiteral(" %"),
                m_mutedColor,
                23,
                20,
                15,
                QFont::DemiBold);
    }
}

bool WMazPlatter::event(QEvent* pEvent) {
    if (pEvent->type() == QEvent::ToolTip) {
        updateTooltip();
    }
    return QWidget::event(pEvent);
}
