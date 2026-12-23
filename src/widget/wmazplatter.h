#pragma once

#include <QColor>
#include <QSharedPointer>
#include <QWidget>

#include "control/pollingcontrolproxy.h"
#include "util/parented_ptr.h"
#include "widget/wbasewidget.h"

class ControlProxy;
class QDomNode;
class SkinContext;
class VisualPlayPosition;
class VSyncThread;

/// Platine de MaZ Mix : anneau de progression, repère de rotation du vinyle,
/// BPM et pitch au centre. Affichage seul, dessiné avec QPainter pour que le
/// texte et l'anneau restent nets, sans fenêtre OpenGL supplémentaire.
class WMazPlatter : public QWidget, public WBaseWidget {
    Q_OBJECT
  public:
    WMazPlatter(QWidget* pParent, const QString& group);

    void setup(const QDomNode& node, const SkinContext& context);

  public slots:
    /// Appelé à chaque image par WaveformWidgetFactory, comme les spinnies.
    void slotRender(VSyncThread* pVSyncThread);

  protected:
    void paintEvent(QPaintEvent* pEvent) override;
    bool event(QEvent* pEvent) override;

  private:
    void slotVinylSpeedChanged(double rpm);

    const QString m_group;
    QSharedPointer<VisualPlayPosition> m_pVisualPlayPos;
    PollingControlProxy m_trackSamples;
    PollingControlProxy m_trackSampleRate;
    parented_ptr<ControlProxy> m_pBpm;
    parented_ptr<ControlProxy> m_pRateRatio;
    parented_ptr<ControlProxy> m_pTrackLoaded;
    parented_ptr<ControlProxy> m_pVinylSpeed;

    double m_playPos;
    double m_angle;
    double m_rotationsPerSecond;

    QColor m_startColor;
    QColor m_endColor;
    QColor m_markerColor;
    QColor m_discColor;
    QColor m_ringColor;
    QColor m_textColor;
    QColor m_mutedColor;
};
