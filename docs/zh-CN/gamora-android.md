# Gamora Android 模型

[中文](gamora-android.md) | [English](../en/gamora-android.md)

### 模型格式

Android 不加载 PyTorch pickle，也不依赖外部 policy server。APK 包含一个只读、
版本化的 actor 权重文件：

```text
app/src/main/assets/gamora/policy_v1.xgp
```

发布模型参数：

| 项目 | 值 |
| --- | --- |
| 架构 | `joint_cnn_fc_v3` |
| 训练码率梯度 | `300, 750, 1200, 1850, 2850, 4300` kbps |
| actor 参数 | 119,617 个 float32 |
| payload 大小 | 478,468 bytes |
| `.xgp` SHA-256 | `951559e7359500c8851f75953a86524f6e60d21a3d7f5c80ed3717b304df2799` |

导出器只接受固定架构、tensor shape 和 6 个 action 的训练梯度。它拒绝
NaN/Inf，并只导出
`joint.*` actor；optimizer、value head、训练状态和 Python pickle 不会进入
APK。原生加载器会再次校验 magic、format version、tensor 长度和 CRC32。

运行时这 6 个 action 保持不变。标准服务端 Feed 的 10 个视频都直接使用精确
BBB 训练梯度；独立 4K Feed 也固定为六档，因此 action 序号直接对应其 UHD
梯度。Gamora 的 feature/action 维度与训练时完全相同，而请求字节数和 QoE
计算使用所选 Feed 的真实 representation。

### 导出 checkpoint

在安装了 PyTorch 的 Linux 构建环境中执行：

```bash
python3 scripts/export_gamora_policy.py \
  /path/to/training/policy.pt \
  /tmp/policy_v1.xgp \
  --metadata /tmp/policy_v1.json \
  --golden /tmp/policy_v1_golden.json \
  --policy-dir /path/to/training/policy/source
```

验证输出后更新：

```text
app/src/main/assets/gamora/policy_v1.xgp
xquic/src/main/cpp/xplayer/android/tests/data/gamora_policy_v1.json
xquic/src/main/cpp/xplayer/android/tests/data/gamora_policy_v1_golden.json
```

同时将导出器打印的 digest 更新到 asset installer 的期望值。不要只替换二进制
并绕过 hash 或 golden。若 checkpoint 改变网络架构、feature layout 或码率梯度，
应提升 `.xgp` format version，并同步修改 exporter、native loader 和测试。

### 验证

```bash
bash scripts/test_xplayer_host.sh
./gradlew :app:testDebugUnitTest :app:assembleDebug
```

host golden 会比较 Python 与 C 的 13-D candidate features、7-D global
features、每个候选与码率组合的 logit，以及 `adjust_decision` 后的最终动作；
损坏模型和错误码率梯度必须被拒绝。

真机诊断：

```bash
adb logcat -s XPlayerNative | grep 'native policy'
```

成功运行应包含 `native policy loaded`、`native policy ladder validated` 和
持续的 `native policy action ... inference_us=...`，且不应出现 policy fallback。
