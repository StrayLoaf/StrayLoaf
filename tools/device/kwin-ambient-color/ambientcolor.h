
#pragma once

#include <QDBusServiceWatcher>
#include <QMatrix3x3>
#include <QTimer>
#include <memory>
#include <unordered_set>

#include "effect/offscreeneffect.h"
#include "opengl/glshadermanager.h"

namespace KWin
{

class AmbientColorEffect : public OffscreenEffect
{
    Q_OBJECT

public:
    explicit AmbientColorEffect();
    ~AmbientColorEffect() override;

    bool isActive() const override;
    void reconfigure(ReconfigureFlags flags) override;
    int requestedEffectChainPosition() const override;
    bool drawWindow(const RenderTarget &renderTarget,
                    const RenderViewport &viewport,
                    EffectWindow *window,
                    int mask,
                    const Region &deviceRegion,
                    WindowPaintData &data) override;

    static bool supported();

private Q_SLOTS:
    void slotWindowAdded(KWin::EffectWindow *window);
    void slotWindowDeleted(KWin::EffectWindow *window);
    void slotServiceRegistered(const QString &serviceName);
    void slotServiceUnregistered(const QString &serviceName);
    void slotPropertiesChanged(const QString &interfaceName,
                               const QVariantMap &changedProperties,
                               const QStringList &invalidatedProperties);
    void stepTowardsTarget();

private:
    void loadShader();
    void querySensor();
    void applyTargetCct(double cct);
    void disableAmbient();
    void updateMatrix();
    void redirectAll();
    void unredirectAll();

    std::unique_ptr<GLShader> m_shader;
    std::unordered_set<EffectWindow *> m_windows;
    QDBusServiceWatcher *m_serviceWatcher = nullptr;

    QMatrix3x3 m_matrix;
    QTimer m_animation;
    double m_targetCct = 0.0;
    double m_currentCct = 0.0;
    bool m_valid = false;

    int m_strength = 100;
    int m_minCct = 3000;
    int m_maxCct = 6500;
};

}
