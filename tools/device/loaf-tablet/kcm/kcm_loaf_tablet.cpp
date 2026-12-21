#include <KPluginFactory>
#include <KQuickConfigModule>

class TabletConfigModule : public KQuickConfigModule
{
    Q_OBJECT

public:
    TabletConfigModule(QObject *parent, const KPluginMetaData &metaData)
        : KQuickConfigModule(parent, metaData)
    {
        setButtons(NoAdditionalButton);
    }
};

K_PLUGIN_CLASS_WITH_JSON(TabletConfigModule, "kcm_loaf_tablet.json")

#include "kcm_loaf_tablet.moc"
