package vendor.samsung.hardware.health;

interface ISehHealth {
    void registerCallback(in IBinder callback);
    void unregisterCallback(in IBinder callback);
    void update();
    void sehWriteEnableToParam(int param, boolean enable);
}
