# Gamora Android Model

English | [中文](../zh-CN/gamora-android.md)

### Model format

Android does not load a PyTorch pickle and does not depend on an external
policy server. The APK contains one read-only, versioned actor-weight file:

```text
app/src/main/assets/gamora/policy_v1.xgp
```

Published model parameters:

| Item | Value |
| --- | --- |
| Architecture | `joint_cnn_fc_v3` |
| Training bitrate ladder | `300, 750, 1200, 1850, 2850, 4300` kbps |
| Actor parameters | 119,617 float32 values |
| Payload size | 478,468 bytes |
| `.xgp` SHA-256 | `951559e7359500c8851f75953a86524f6e60d21a3d7f5c80ed3717b304df2799` |

The exporter accepts only the fixed architecture, tensor shapes, and
six-action training ladder. It rejects NaN and infinity and exports only the
`joint.*` actor.
Optimizer state, value heads, training state, and Python pickle data are never
packaged. The native loader validates the magic, format version, tensor
lengths, and CRC32 again on the device.

At runtime those six actions remain unchanged. In the standard server feed,
action indices map directly to the exact BBB training ladder for all ten
videos. The isolated 4K feed also has six fixed rungs, so indices map directly
to its UHD ladder. Gamora therefore keeps exactly the feature/action dimensions
it was trained with, while byte-size and QoE evaluation use the selected
feed's actual representation.

### Export a checkpoint

Run the exporter in a Linux environment with PyTorch installed:

```bash
python3 scripts/export_gamora_policy.py \
  /path/to/training/policy.pt \
  /tmp/policy_v1.xgp \
  --metadata /tmp/policy_v1.json \
  --golden /tmp/policy_v1_golden.json \
  --policy-dir /path/to/training/policy/source
```

After verifying the output, update:

```text
app/src/main/assets/gamora/policy_v1.xgp
xquic/src/main/cpp/xplayer/android/tests/data/gamora_policy_v1.json
xquic/src/main/cpp/xplayer/android/tests/data/gamora_policy_v1_golden.json
```

Update the asset installer's expected digest with the value printed by the
exporter. Do not replace the binary while bypassing its hash or golden data.
If a checkpoint changes the network architecture, feature layout, or bitrate
ladder, increment the `.xgp` format version and update the exporter, native
loader, and tests together.

### Verification

```bash
bash scripts/test_xplayer_host.sh
./gradlew :app:testDebugUnitTest :app:assembleDebug
```

The host golden test compares Python and C results for the 13-dimensional
candidate features, seven-dimensional global features, logits for every
candidate/rate pair, and the final action after `adjust_decision`. Corrupt
models and incompatible bitrate ladders must be rejected.

Device diagnostics:

```bash
adb logcat -s XPlayerNative | grep 'native policy'
```

A valid run reports `native policy loaded`, `native policy ladder validated`,
and recurring `native policy action ... inference_us=...` messages without a
policy fallback.
