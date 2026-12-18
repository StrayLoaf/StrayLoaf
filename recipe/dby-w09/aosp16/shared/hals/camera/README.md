# DBY-W09 相机后端

更新时间：2026-12-18 12:39 +08:00

本单元提供 vendor 侧相机服务与 libcamera 0.8.0 图像处理库，对外实现 Android AIDL
CameraProvider V1，实例名为 `internal/0`，设备名分别为 `device@1.0/internal/0`（后摄）
与 `device@1.0/internal/1`（前摄）。服务加载 libcamera 的 camera3 HAL 模块
`/vendor/lib64/hw/camera.default.so`，由 simple pipeline 驱动 `qcom-camss` 与两颗传感器。

当前已打通服务注册、相机枚举、静态元数据、预览与对比度自动对焦；自动对焦由 softisp IPA
的 `Af` 算法与 simple pipeline 的镜头事件配合完成，Android HAL 暴露标准 Camera2 对焦控制与
结果元数据。

## 目录

| 路径 | 内容 |
|:--|:--|
| `libcamera/` | 上游 libcamera v0.8.0 源码，保留 `COPYING.rst`、`LICENSES/` 与 `.tarball-version`，带设备补丁 |
| `provider/` | AIDL CameraProvider 服务端，`main.cpp`、`CameraProvider.cpp`、`CameraDevice.cpp` 与 `CameraSession.cpp` |
| `config/camera_hal.yaml` | libcamera Android HAL 的相机 ID 与朝向配置 |
| `build.sh` | 独立交叉构建脚本，不经过 Soong |

## 构建

`build.sh` 作为配方 `camera` 单元的 `build.script` 执行，工作目录为铺好的源码树根。
宿主需要 AOSP 源码树（默认 `/mnt/aosp`，可用 `STRAYLOAF_AOSP_TREE` 指定）、NDK（默认
`/opt/android-ndk`，可用 `ANDROID_NDK_HOME` 指定）、`cmake`、`meson`、`ninja`、
`pkg-config`、`openssl`，以及带 `jinja2`、`ply`、`yaml` 模块的 `python3`（Arch 包
`python-jinja`、`python-ply`、`python-yaml`）。

构建步骤：

1. 用 AOSP `external/` 的 libyaml、libyuv、libexif、libjpeg-turbo 与
   `hardware/libhardware` 交叉编译静态库到 `build/stage`；liblog 只导出公开接口，脚本生成
   一份 `log/log.h` 兼容头，并把 `property_get` 与 sphal 加载器接到 NDK 的 libc。
2. 用 Meson 交叉构建 libcamera，开启 `simple` pipeline、`softisp` IPA 与 GPU 软 ISP；
   安装前缀为 `/vendor`，数据目录与配置目录同为 `/vendor/etc/camera/libcamera`。
3. 用 AOSP 的 `aidl` 工具按冻结 API 版本 1 生成 provider、device、common、metadata、
   graphics common 与 fmq 的 NDK 头与源码，编成静态库；再与 `camera_metadata` 及 provider
   源码链接出 `/vendor/bin/hw/android.hardware.camera.provider-V1-service`。
4. 整理 `out/`：可执行文件、`libcamera.so`、`libcamera-base.so`、`libc++_shared.so`、
   IPA、`camera.default.so`、`camera_hal.yaml` 与 `softisp/uncalibrated.yaml`。

产物的 NEEDED 闭包只依赖系统 LLNDK 的 libc、libm、libdl、liblog、libbinder_ndk、
libEGL 与 libGLESv2，其余库随 `camera-root` 落在 `/vendor/lib64`。

## libcamera 设备补丁

1. `src/libcamera/ipa_manager.cpp`：交叉构建没有 libcrypto 或 gnutls，无法校验模块签名。
   内置开源 IPA 随 vendor 镜像发布，这里在无加密库时跳过签名校验并在进程内加载；
   配置中的 `ipa.force_isolation` 仍优先。
2. `src/android/camera_capabilities.cpp`：simple pipeline 的软件 ISP 输出 32 位 RGB，而
   Android HAL 的格式表只列 NV12/NV21。为 YCbCr_420_888 与 IMPLEMENTATION_DEFINED 增加
   RGB888、XRGB8888、ARGB8888、XBGR8888 与 ABGR8888 作为后备格式，使静态元数据生成阶段
   能够完成格式映射；流映射与 RGB 到 NV12、JPEG 的后处理由 `CameraStream` 完成。

## 设备侧接入

- `shared/vendor/camera.rc`：服务名 `vendor.camera.provider`，以 `cameraserver` 用户、
  `system media camera` 组运行，带 `SYS_NICE` 能力；日志经 libcamera syslog 输出。
- `shared/vendor/vintf/android.hardware.camera.provider.xml`：声明 AIDL V1 实例
  `ICameraProvider/internal/0`。
- `shared/lists/camera.list` 与配方 `camera-root`：把产物铺进 `/vendor`，二进制沿用平台策略
  的 `hal_camera_default_exec` 标签。
- `shared/vendor/ueventd.rc` 与 `shared/selinux/vendor_file_contexts`：`/dev/media*` 与
  `/dev/v4l-subdev*` 改为 `media:media 0660` 并标成平台的 `video_device`。
- `shared/selinux/vendor_sepolicy.cil`：平台镜像不含 AOSP 的 `hal_camera_default.te`，这里补
  域、exec 类型、init 过渡、sysfs 枚举、memfd 共享参数区与 GPU/图形属性许可。

## 自动对焦

- 清晰度评价来自软件 ISP 统计帧中的 16×12 绿色通道梯度网格，按 `AfWindows` 覆盖面积做权重
  归一化，并除以格子内绿色亮度，降低曝光变化对评分的干扰。
- softisp IPA 新增 `Af` 算法，支持 `AfMode` 的 Manual、Auto、Continuous，以及 `AfTrigger`、
  `AfPause`、`AfMetering`、`AfWindows` 与 `LensPosition`。`LensPosition` 以屈光度表示，
  0 至 10 屈光度线性映射到 DW9714V 的 0 至 1023 码值。
- 对焦搜索限制在 0 至 768 码值内，从上次对焦位置或默认位置开始，先以 96 码值粗步长做爬山
  探测，再在最佳点附近做 5 点细化；镜头每帧最多移动 12 个码值，目标位置保持 3 帧后使用
  下一帧清晰度统计，连续模式在评分持续下降后重新对焦。
- simple pipeline 将 `focusLens()->setFocusPosition()` 接入 IPA 的 `setLensControls` 事件；
  Android HAL 在静态元数据中声明 `OFF`、`AUTO`、`CONTINUOUS_VIDEO`、`CONTINUOUS_PICTURE`
  四种模式，一步映射 `AF_TRIGGER`、`AF_REGIONS` 与 `LENS_FOCUS_DISTANCE`，并在结果中回报
  `AF_STATE`、`LENS_FOCUS_DISTANCE`、`LENS_STATE` 与 `AF_REGIONS`。
- 相机应用默认使用后摄连续对焦；点击取景区域时按预览矩阵反算传感器坐标，切换 `AUTO` 模式
  并触发选点对焦，覆盖层显示搜索、成功与失败状态；前摄保持固定对焦。

## 当前验证

在 `dby-w09/aosp16` 实机上以 Enforcing 模式启动，`service list` 出现
`android.hardware.camera.provider.ICameraProvider/internal/0`，`dumpsys media.camera`
报告 2 个相机设备：

- `device@1.0/internal/0`：Facing Back，Orientation 270；
- `device@1.0/internal/1`：Facing Front，Orientation 90。

libcamera 以 simple pipeline 识别 `s5k3l6 20-0010` 与 `hi846 22-0021`，软件 ISP 成功创建
memfd 参数区并加载 `ipa_softisp`。两颗传感器目前仍使用 `uncalibrated.yaml`，缺少各自的
`CameraSensorHelper` 与调参文件。

后摄在连续模式与点击对焦下完成粗搜索与细化，实机对焦位置约 240 至 292 码值，
`afState` 正常回报 `PASSIVE_FOCUSED` 与 `FOCUSED_LOCKED`；前摄保持固定对焦。

## 已知限制

- 两颗传感器的增益换算、黑电平、LSC/CCM/AWB 标定属于后续阶段；对焦行程 0 至 768 码值、
  默认位置与 10 屈光度的线性映射为未标定估计，后续按模组实测数据修正。
