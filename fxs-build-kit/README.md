# PT1570-H10 FXS 实验构建

用于用户授权的 PT1570-H10-CT 备用设备。设备现已运行 CU 板型 OpenWrt，但当前镜像没有 FXS/ALSA 包。此目录生成新的、内核与驱动匹配的 CU 板型实验固件，后续再验证 CT 实物的 LE9641 接管。它不代表运营商固话已经恢复。

## 构建内容

- OpenWrt refactor 固定到 `d92c331f0666b57ecf1e53d88d1c5ca48c9101ff`，该版本已合并 PT1570-H10-CU。
- rtl9617c feed 固定到 `370ee78b32cb7b7b230d77c179280efbd075c1c2`，FXS 子模块固定到 `aaf9adfd00a1fc0f3b5dbd608791d79a2ff02f93`。
- 使用 `youhua_pt1570_h10_cu_2p5g` 目标，保留上游默认包，增加 `audio-support`、`kmod-sound-core`、`kmod-rtl9617c-fxs`、`rtl9617c-fxs-tools` 和 LuCI FXS 中文界面。V90d 不选。
- 在 PT1570 CU DTS 追加 `&fxs { status = "okay"; };`，不改 pinmux、供电、阻抗或振铃 profile。后者仍需 CT 实机验证。
- 不包含任何设备备份、MAC、PON SN、运营商账号或个人配置。新固件不会自动写入现机。

## 使用 GitHub Actions

工作流文件位于 fork 根目录 `.github/workflows/pt1570-fxs.yml`；此套件位于 fork 的 `fxs-build-kit/`。在 Actions 中手动运行 **PT1570 H10 FXS firmware**。工作流使用 Ubuntu 24.04，最多运行6小时；首次完整工具链构建可能需要较长时间。

构建依次执行：固定源码 checkout、更新 feeds、准备板级与包配置、下载源码、`make -j2 V=s`、静态产物检查。除固定的 rtl9617c feed 外，其他 feeds 采用上游定义并记录实际提交；此版本不能称为所有输入完全冻结。源码 URL 下载失效或移动 feeds 与主树不兼容时，构建会失败并保留日志。

成功产物 `pt1570-h10-fxs-firmware-<run>` 包含：

- CU sysupgrade ITB、manifest、profiles、buildinfo、SHA256。
- 全部匹配的 APK，便于之后离线补包。
- 准备与最终完整配置、DTS补丁、源码记录、`fxs-build-verification.json`。

无论成败均保存日志产物，固件产物只在静态检查通过后上传。静态检查要求 FXS/ALSA 必需包存在、ITB SHA256正确、每个镜像 kmod APK 的 kernel 依赖与镜像 manifest 完全一致。它不证明设备能启动或电话口通过。

## 后续实机顺序

1. 复核构建成功状态及校验报告，下载固件和配套APK。
2. 保留现有整片回滚备份，核对 board metadata、分区与恢复入口，安排新固件刷写。
3. 启动后先读 dmesg、SLIC 标识、`/dev/fxs0`、sysfs、ALSA状态。
4. 在无座机条件下验证数字 PCM/ZSI 环回、连续媒体计数、资源释放与错误计数。
5. 有座机后验证真实摘挂机、DTMF、振铃、听筒双向音频；取得运营商线路后再做 H.248 实际接入。

上游 `fxs-bridge loopback` 只检查采样值是否落在固定 ramp 范围，且未严格检查 ioctl 和完整样本量。因此其 PASS 不能直接记为逐样本、逐序列比特精确验收；后续应保存变化测试序列并独立核对。
