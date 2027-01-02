<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# 小米平板 7 Pro 相机验证

**前后摄像头尚不能实拍。** 驱动默认关闭。只有显式传入 `muyu-camera=1` 才进入驱动探测流程。该开关不会补齐硬件初始化，也不会安装相机扩展。

## 后摄身份探测

在本机 OS4.0.4.0.XOYCNXM 的 ODM 模组描述里，后摄 `o81_qtech_s5kjn1sq03_wide_i` 使用 16 位寄存器地址 `0x0000`，预期读回 `0x38e1`。Android 成功记录里的 `0x20` 是 8 位写地址，对应 CCI0 主机 1 上的 7 位地址 `0x10`。前摄 `o81_aac_ov32d40_front_i` 的 ID 寄存器为 `0x300a`，预期值 `0x5632`，GENI SE8 的 7 位地址为 `0x20`。两者不能共用地址换算或上电顺序。

[后摄探测事务](../drivers/soc/camera/MuyuCameraProbe.h)只接受显式请求和完整的板级资源提供方。它要求独占空闲的 CCI0，先核实两个主机的队列、读 FIFO 和中断状态。后摄依次申请 BOB、CUSTOM1，拉低复位，申请 VIO、VDIG、VANA，再释放复位并开启 19.2 MHz MCLK0。模组给出的各步延时共 18 ms，其中最后一步为 12 ms。探测不请求镜头的 VAF，不访问闪光灯或前摄。CCI0 源时钟为 37.5 MHz，Fast Plus 时序与设备树一致。主控端只写寄存器选择地址，再读回两个字节，独立执行两遍。

关停先确认 CCI 已空闲，再按模组的 7 步下电序列关闭 MCLK0、拉低复位、依次归还 VANA、VDIG、VIO、CUSTOM1 和 BOB。只回收已尝试的步骤。任何一步无法确认，都保留未完成的资源及所有权，以便同一对象重试清理。回收成功后仍需重新探测，不能沿用中断的结果。

现有内核还没有接入独占、引脚、供电和父时钟提供方。只读诊断集合发布 `muyu-camera-rear-id-expected` 和 `muyu-camera-rear-id-register`，其 `muyu-camera-rear-id-read` 为假。默认开流表仍为空，申请 48 MiB 采集缓冲区前返回设备未就绪。主机模型通过不能代替平板读回。

## 后摄探测用 CAM_CC 时钟

[后摄子时钟后端](../drivers/soc/camera/MuyuRearCamcc.h)可通过 `RearProbeOps::camcc` 接入同一个身份事务。该路径要求 `clock` 回调留空。板级所有者必须先确认 CAM_CC 独占、总线、GCC 相机 AHB、Titan 顶层供电、两路锁定父时钟和三条电源轨，并保持到回收结束。后端只处理两条子时钟，不直接改动共享 PLL、引脚或电源轨。

|用途|原厂父时钟输出|分频|目标频率|相对 CAM_CC 的 CMD 与分支偏移|
|---|---|---|---|---|
|CCI0|PLL0 偶分频输出 600 MHz|1/16|37.5 MHz|0x131cc、0x131e4|
|MCLK0|PLL2 960 MHz|1/50|19.2 MHz|0x15000、0x15018|

采自本机 `camcc-cliffs.ko` 的频率表、父时钟映射、PLL 配置及电压表，与 FDT 的 CCI0 和后摄时钟编号交叉核对。MCLK0 的 M、N、D 字段依次为 `01 ce cd`。PLL0 的 MXC 最低虚拟等级为 0xc0，PLL2 的 MX 最低等级为 0x80。另保留 O81 的 MMCX 下限 0x140。已有相机低档 MXC 请求无法单独满足 PLL0 要求。

CCI0 在首次检查总线之前开启，MCLK0 在模组序列第八步开启。仅接管已停用的分支。更新或停钟无法确认时保留所有权，等待同一事务重试。两路分支恢复原配置后才归还父资源。

只读集合在 `muyu-camera-rear-` 下发布 `cci-parent-hz-required`、`cci-hz-required`、`mclk-parent-hz-required`、`mclk-hz-required`、`mxc-min-vlvl`、`mx-min-vlvl` 和 `mmcx-floor-vlvl`。这些都是静态要求。该集合的 `camcc-provider`、`votes-requested`、`id-read` 均为假，不访问摄像头硬件。

## 原厂资料复核

[离线检查工具](../tools/probe/check-muyu-camera-module.py)读取本机已有的设备树、Android 探测记录、`camera.ko` 内的 BTF 类型表和两份带 CRC 的 QTI 模组描述。它不装载模块，不导出厂商寄存器表，不连接平板。将下列路径变量设为本机对应文件或目录。模组来自 ODM 的 `lib64/camera`，相机驱动来自 vendor_dlkm 的 `lib/modules`。

~~~sh
python3 -B tools/probe/check-muyu-camera-module.py \
  --fdt "$FDT" --android-probe "$CAMERA_PROBE" --camera-ko "$CAMERA_KO" \
  --rear-module "$MODULES/com.qti.sensormodule.o81_qtech_s5kjn1sq03_wide_i.bin" \
  --front-module "$MODULES/com.qti.sensormodule.o81_aac_ov32d40_front_i.bin"
python3 -B tests/tools/test_muyu_camera_module.py
~~~

本机核对了 17 项板级常量，另核对 CCI 时钟、引脚、寻址、上电和下电步骤。小米模块的 BTF 枚举中 `SENSOR_BOB` 为 13。检查器还将 RAW10 主数据包与模组中的宽、高、行长及帧长设置交叉核对，再用[现有环形缓冲校验器](../drivers/soc/camera/MuyuCameraRing.h)核对容量。按合成台架的 64 字节行对齐，结果如下。

| 主图像 | 行字节 | 单帧字节 | 16 MiB 单槽 |
|---|---:|---:|---|
| 8160 × 6120 | 10,240 | 62,668,800 | 放不下 |
| 4080 × 3060 | 5,120 | 15,667,200 | 可容纳 |
| 4080 × 2296 | 5,120 | 11,755,520 | 可容纳 |
| 3840 × 2160 | 4,800 | 10,368,000 | 可容纳 |

后三种模式另有数据类型 `0x30`，不能拼入主图像 `0x2b`。类型含义可对照 [Linux CSI-2 数据类型](https://github.com/torvalds/linux/blob/master/include/media/mipi-csi2.h#L37-L42)。容量核对尚未验证 VFE 写回步长、Bayer 排列或任何模式的真实出图。优先验证 4080 × 3060，可与已有合成台架共用尺寸。前摄仍须处理 CSIPHY4 的 AON 交接。

复核依据包括本机固件及 [Linux BTF 格式说明](https://docs.kernel.org/bpf/btf.html)、[Linux CCI 控制器](https://github.com/torvalds/linux/blob/master/drivers/i2c/busses/i2c-qcom-cci.c)和[高通相机电源步骤处理](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8650/blob/oneplus/sm8650_v_15.0.0_oneplus12/vendor/qcom/opensource/camera-kernel/drivers/cam_sensor_module/cam_sensor_utils/cam_sensor_util.c#L2217-L2221)。通用平台的枚举不完整，板级编号以本机模块为准。

## 已验证的范围

| 组件 | 离线验证内容 |
|---|---|
| [ABI v2 环形缓冲区](../drivers/soc/camera/MuyuCameraRing.h) | 3 个 16 MiB 槽位，单客户端独占。消费端按槽号和序列号释放帧。队列满时只回收未租出的就绪帧。覆盖重复释放、陈旧序号、分配中取消及休眠后返回的旧请求。 |
| [ISP](../userland/camera-extension/MuyuCameraIsp.h) | 合成 RAW10 的 4 种 Bayer 排列、180 度旋转、BT.709 视频范围 420v 及 BGRA 输出。镜头阴影校正按径向模型测试，两个传感器的默认校正强度均为零，等待实机标定。 |
| [对比度自动对焦](../userland/camera-extension/MuyuCameraFocus.h) | 合成清晰与模糊图案、过曝排除、峰值搜索和步进边界。镜头实际位移尚未验证。 |
| [CoreMediaIO 扩展](../userland/camera-extension/MuyuCameraExtension.m) | 前后摄像头均声明内置传输类型，保留小米设备标识。验证了防频闪配置、合成帧从环形缓冲区到 BGRA 的处理和释放。系统相机枚举与应用授权需在设备上验证。 |

在仓库根目录运行以下命令。macOS 上的扩展测试分别执行并行条带处理与串行回退。联合用例在同一进程内传递 ABI 记录，不经过实际内核映射。

```sh
bash drivers/soc/camera/tests/run-host-tests.sh
for suite in isp focus shading extension; do
  MUYU_CAMERA_SUITE="$suite" bash userland/camera-extension/tests/run-host-tests.sh || exit 1
done
python3 -B tools/host-tests.py --sanitize --run drivers/soc/camera/ userland/camera-extension/
```

## 硬件验收

[驱动](../drivers/soc/camera/MuyuCamera.cpp)中传感器开流和镜头移动回调仍会返回失败。接入板级资源后，先在不启动 CSI、DMA 或镜头的条件下执行后摄 ID 双读，并确认各项资源已经归还。随后核对 CSIPHY 供电与时钟、传感器初始化、VFE/DMA 写入与帧完成通知，再验证实际焦点、边缘亮度和连续开关流。旧版虚拟 USB 控制器另需生成的 `OriginalUsbUvcABI.h`，不属于原生 CMIO 驱动的编译检查。
