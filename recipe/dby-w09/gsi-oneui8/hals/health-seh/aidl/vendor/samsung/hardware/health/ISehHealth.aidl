// Samsung 私有的 health 扩展接口，由 IHealth/default 的 binder extension 暴露。
//
// 这份 AIDL 只作文档：真正的服务端是 health-seh/main.cpp 里手写的 AIBinder
// 类，不经过 AIDL 生成（生成的实现会读取入参，而框架传来的回调 binder 标了 VINTF
// 稳定，读入实测以 BAD_TYPE 失败，见 main.cpp 的文件头）。这里保留接口形状，
// 是为了把反编译得到的事务号与参数固定下来。
//
// 接口名与四个事务的顺序来自 OneUI X710ZCS5DZA1 的 services.jar 里
// ISehHealth$Stub$Proxy 的反编译结果：registerCallback=1、unregisterCallback=2、
// update=3、sehWriteEnableToParam=4。
//
// 回调参数是 IBinder，Samsung 原接口用的是 ISehHealthInfoCallback：客户端写的是裸
// writeStrongBinder，服务端收到之后按回调接口的事务号 1 主动上报 SehHealthInfo（
// Samsung 私有的 parcelable，字段顺序见 main.cpp 的文件头）。
package vendor.samsung.hardware.health;

interface ISehHealth {
    void registerCallback(in IBinder callback);
    void unregisterCallback(in IBinder callback);
    void update();
    void sehWriteEnableToParam(int param, boolean enable);
}
