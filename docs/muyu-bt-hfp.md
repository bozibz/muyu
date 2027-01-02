<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# HFP 协商核验

小米平板 7 Pro 的原厂常规角色为音频网关 AG，耳机为免提端 HF。下面是为[回放器](../drivers/soc/bluetooth/replay/README.md)构造的 mSBC 协商示例。每个控制命令只匹配自己的终结响应。实际控制链由宿主蓝牙协议栈管理。

|方向|示例|检查点|
|---|---|---|
|HF → AG|`AT+BRSF=128`|HF 声明协商能力|
|AG → HF|`+BRSF: 512`，随后独立一行 `OK`|特征交换完成|
|HF → AG|`AT+BAC=1,2`|列表必须含 CVSD，禁止重复、空项和不支持的编号|
|AG → HF|`OK`|更新已确认列表，`advertised=3`|
|HF → AG|`AT+BCC`|可选的 HF 发起路径|
|AG → HF|`OK`|对应 BCC。AG 主动时省略这一行和前一行|
|AG → HF|`+BCS: 2`|`proposed=msbc`，此时尚无新选择|
|HF → AG|`AT+BCS=2`|必须与提议相同|
|AG → HF|`OK`|发布 `selected=msbc`，清空提议|

只有提议、对端确认和最后的成功响应相符时才能提交选择。错误响应、互相矛盾的编号及新一轮协商不能沿用未完成结果。未协商时的 CVSD 回落须单独记录。对端宣称支持 mSBC、出现 BCC 或解析出 H2 字节均不能单独证明宽带通话。

[HfpNegotiation.h](../drivers/soc/bluetooth/HfpNegotiation.h)负责离线判定。可对照[合成控制测试](../drivers/soc/bluetooth/tests/hfp_negotiation_host.cpp)和[原厂配置检查](../drivers/soc/bluetooth/tests/check_muyu_hfp.py)。HCI 同步链路还须核实连接状态、实际句柄、空口编码、主机编码及数据路径，参见[语音格式与状态](muyu-bt-voice.md)。
