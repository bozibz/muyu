# VP9 与 AV1 的 4K 画面抽样

独立诊断模式 `--verify-ivf-samples` 只接受两个指定的合成运动样片。它在每次有效输出回调内锁定 420v 缓冲区，按提交索引检查时间戳和 Y、Cb、Cr 值。普通解码测速不启用这项操作。

## 在主机生成参考

将 `STREAMS` 指向存放两段 120 帧原始 IVF 的目录，`OUT` 指向新建的输出目录。需要带 vp9 和 libdav1d 软件解码器的 FFmpeg。生成器逐帧读取管道，只保存抽样值，拒绝覆盖现有文件。它会核对输入和参考文件各自的 SHA-256。

```sh
for c in vp9 av1; do
    python3 tools/lab/bench/make-ivf-samples.py --codec "$c" \
        "$STREAMS/$c-4k-motion.ivf" "$OUT/$c-4k-motion.mvs"
done
```

每份参考文件为 172,856 字节。56 字节的头部记录标记 `MUYUIVF1`、编码、尺寸、帧数、帧率、网格与片源摘要，随后按帧和行优先顺序保存每个位置的四个亮度值及一对 Cb、Cr。20×12 个网格中心均与 2×2 亮度块对齐，生成时须确认每个分量都能单独区分全部 120 帧。

## 判读探针输出

使用匹配的 IVF 与参考路径。示例参数适用于分别运行的两个诊断任务。

```sh
video-vt-bench --vp9-4k --vp9-ivf vp9-4k-motion.ivf --verify-ivf-samples vp9-4k-motion.mvs
video-vt-bench --av1-4k --av1-ivf av1-4k-motion.ivf --verify-ivf-samples av1-4k-motion.mvs
```

默认连续运行 240 帧。可以用 `--codec-frames` 指定更多完整的 120 帧循环。从首帧起全部检查，不允许设置正数预热。结果是独立的 `ivf-samples` JSON，`timing_excluded` 为真，未输出吞吐成绩。另用不带这个选项的探针测量吞吐量。

- 确认 `all_ok`、`runs[0].delivery.complete`、`runs[0].sample_verification.passed` 均为真，并独立核对驱动记录和退出后的生命周期。
- 每个索引须恰好交付一次，PTS 以秒为单位，应等于帧索引除以 30。每次检查 960 个 Y 值和 240 对色度。样本值必须完全相等。默认两轮应有 240 个匹配帧、230,400 个亮度值、57,600 对色度和 1 个匹配的循环边界。
- `first_bad_index` 从零开始。若值为 120 而 `first_observed_phase` 为 119，第二轮首帧取到了上一轮末帧的抽样值。无法精确匹配其他帧时后者为 −1。时间戳分别计入 `pts_errors`，色度次序互换计入 `swapped_uv_frames`。

抽样无法排除未覆盖区域的差异，或时间戳也被更新、画面相同的前一轮同位置旧帧。合法复用 IOSurface 也不代表返回了旧画面。`full_frame_verified` 保持为假。

## 主机回放

`python3 tools/host-tests.py --run test_ivf_samples test_video_delivery --sanitize` 覆盖网格、边界、单值错误和回调索引。Darwin 下还可直接将两轮 FFmpeg 输出送入实际 Objective-C 回调。夹具会注入旧帧、错序、错误时间戳、色度交换和单分量误差。VP9 参考由 FFmpeg 原生 vp9 生成，回放使用 libvpx-vp9。AV1 两步均使用 libdav1d。

```sh
clang -fobjc-arc -O2 -Wall -Wextra -Werror -fsanitize=address,undefined \
    -fno-sanitize-recover=all -framework Foundation -framework VideoToolbox \
    -framework CoreVideo -framework CoreMedia -framework IOKit -framework IOSurface \
    tests/tools/test_ivf_samples_callback.m -o "$OUT/samples-callback"
for c in vp9 av1; do
    decoder=libdav1d
    if [ "$c" = vp9 ]; then decoder=libvpx-vp9; fi
    input="$STREAMS/$c-4k-motion.ivf"
    ffmpeg -nostdin -v error -xerror -protocol_whitelist file,pipe -stream_loop 1 \
        -hwaccel none -threads 2 -c:v "$decoder" -f ivf -i "$input" \
        -map 0:v:0 -an -sn -dn -fps_mode passthrough -pix_fmt nv12 \
        -threads 1 -filter_threads 1 -f rawvideo pipe:1 \
      | "$OUT/samples-callback" "$c" "$input" "$OUT/$c-4k-motion.mvs"
done
```
