<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# Muyu USB-C 外接显示器

**当前只完成控制器和主机验证，尚未在真实显示器上出图。** 普通镜像仍不加载 `PianoDp`。单独的 `--peripheral-probes` 构建只发布板级描述，即使传入 `piano-dp=3`，控制级别也固定为 0。端口报告的 HPD 高电平只能说明存在显示连接信号。

## 模式选择与失败处理

- 以 Muyu 本地 FDT 的 `reg`、像素时钟上限 675,000 kHz、链路上限 540,000 kHz 和 WCD939x 线路为准。DP 控制器节点名中的单元地址和实际地址有差异。未使用 OPD2404 的 I²C 总线、HBR3 或显示管线配置。
- [控制器](../drivers/soc/display/PianoDp/PianoDpCore.h)解析详细时序和 CTA 视频数据块中的 24 种逐行 VIC。仅有隔行、仅有 4:2:0 或无法匹配的声明不生成桌面模式。诊断级别 2 的测试图在没有有效 EDID 且链路预算足够时仍可尝试默认时序。
- 从协商通道数、接收器上限和本机上限共同计算候选模式。链路降速后，按实际训练结果重新检查 8 位 RGB 的传输预算。每次模式切换比对时钟、有效区、前沿、同步脉宽、消隐与极性。DP 接管 DMA3/4 之前先验证两侧切片的布局和地址范围。
- 同伴和通道未变、状态正常的 HPD 中断保留当前模式。下游状态变化后重新探测。切换失败时先恢复原时序，恢复也失败就取消公布模式，按依赖顺序回收资源。遇到撤销被拒，状态报告 `cleanup=1`，保留必要的上游依赖，下一次处理事件时先重试回收。
- [控制器 C 接口](../drivers/soc/display/PianoDp/PianoDp.cpp)只允许完整的端口 0 现代通知驱动会话，不再因显示事件另发 UCSI 数据角色请求。PMIC 仍由原来的 MuyuPower 管理。

## 可复现的离线验证

在项目根目录运行以下主机测试。硬件替身使用进程内存，不访问平板或物理寄存器。

~~~sh
python3 -B tools/host-tests.py --sanitize --run \
  drivers/soc/display/PianoDp/tests/run-host-tests.sh \
  tests/tools/test_muyu_port_routes.py \
  tests/tools/test_peripheral_collection.py
~~~

[模式和故障注入](../drivers/soc/display/PianoDp/tests/dp_modes_host.cpp)覆盖 256 种 SVD 编码、360 种通道与时序组合、20 个启动故障、8 个撤销故障和 100 次正常 HPD 中断。[C 接口测试](../drivers/soc/display/PianoDp/tests/piano_dp_bridge_host.cpp)直接编译生产控制器，在内存映射中核对 7 个初始化失败点、降速后的可见模式、错误恢复和只读构建的默认关闭状态。

| 合成输入 | 基线 `b7ca5cd7` | 本次结果 |
| --- | --- | --- |
| 只声明 720p60 | 选择 1080p60 | 选择 720p60 |
| 只声明 4K60，4 通道 HBR2 | 选择 1080p60 | 选择 4K60 |
| 仅有不支持的隔行时序 | 选择 1080p60 | 不公布模式 |
| EDID、训练、带宽、像素时钟或扫描启动失败 | 仍保留 5 到 7 项供电或时钟申请 | 撤销成功后均为 0 |
| 请求与当前模式同尺寸、前沿不同 | 接受 | 拒绝，保留原模式 |

## 仍需实机确认

1. 真机阶段先由现有 PMIC 管理者提供当前连接的有效方向、通道、HPD 和连接代次，确认不会抢占 USB 数据通路。需实现并核验板级 WCD939x、时钟、电源、QMP 校准和 AUX 通路，读取真实 DPCD、EDID 及校验和。
2. 源端训练图案、主链路参数和测试图输出仍需实机编程及回读确认。随后验证显示管线独占、帧中断、映射回收和显示器实际画面。
3. 可选 [IOMFB 桥](../drivers/soc/display/PianoDp/PianoExternalDisplay.cpp)的模式选择已按活动时序调整，但它未加入编译或链接。本项目的 [构建脚本](../tools/build-support/drivers.py)生成 `IOMobileFramebufferABI.h`，其方法签名和旧桥依赖的 `NativeLegacyRequest.h`、`OriginalLegacyFramebufferABI.h` 不同。必须先适配现有 ABI 并完成桌面帧提交，再验证系统热插拔和应用显示。

## 对照资料

同代设备的 [OPD2404 控制器](https://github.com/breezeczz/UniXNU-caihong/blob/61f63c4f2547f3c8ce738542640aa856c62b3d65/package/PadDp.cpp) 用于核对发现、训练和时序选择的先后关系。CTA 数值与 SVD 的原生位语义参照 [DRM 的 CTA 时序与解析](https://github.com/torvalds/linux/blob/v6.15/drivers/gpu/drm/drm_edid.c#L727-L1236) 和 [SVD 映射](https://github.com/torvalds/linux/blob/v6.15/drivers/gpu/drm/drm_edid.c#L4345-L4353)。下游变化和接收端计数字段参照 [DPCD 状态定义](https://github.com/torvalds/linux/blob/v6.15/include/drm/display/drm_dp.h#L697-L722)。本次以独立实现核对公开协议，不导入其他平台的模拟 PHY 配置。
