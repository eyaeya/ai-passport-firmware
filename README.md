# AI Passport 卡片固件

面向采用 8 MiB Flash 的 ESP32-C3 AI Passport 卡片，包含日常使用的应用固件和独立启动的 Recovery 固件。

| 源码 | 正式版本 | 用途 |
| --- | --- | --- |
| [应用固件](firmware/) | 0.1.16 · OTA 修订 7 | 录音、播放、卡端存储、蓝牙控制与 Wi-Fi 同步 |
| [Recovery 固件](recovery/) | 0.6.6 · OTA 修订 3 | 通过蓝牙建立恢复会话，接收并校验应用镜像，安装后返回应用 |
| [协议与布局定义](contracts/) | 随本次发布 | C 协议头、响应编码和 Flash 布局常量 |

应用 0.1.16 修复了蓝牙分片读取 Recovery 状态时可能拿到不同快照的问题。录音需要有效的绝对时间。同步时，手机持久保存并读回校验原音后向卡片确认，卡片持久保存确认后才允许回收录音空间。

## 下载自动构建

固件源码、协议或构建配置更新后，GitHub Actions 会构建并验证应用与 Recovery 镜像。打开对应提交的成功运行，在 **Artifacts** 下载两个 ZIP。发布 GitHub Release 时，工作流会构建标签对应的源码，并将两个 USB 刷机 ZIP 附到该 Release。也可以手动运行，填写已有 Release 的标签时，工作流会先核对该标签与构建提交的固件源码是否一致。每份下载包包含源码提交、版本、写入偏移和 SHA-256。Actions 页面上的产物保留 90 天，Release 附件可直接下载。 [构建记录](https://github.com/eyaeya/ai-passport-firmware/actions/workflows/build-firmware.yml) · [USB 刷写说明](FLASHING.md)

## 从源码构建

准备 Git 和 [ESP-IDF 5.5.3](https://docs.espressif.com/projects/esp-idf/en/v5.5.3/esp32c3/get-started/)，使用 Bash 或 Zsh。在本仓库根目录运行以下命令。首次构建应用时，ESP-IDF 组件管理器会按 [锁文件](firmware/dependencies.lock) 下载依赖。

```sh
git clone --branch v5.5.3 --recursive https://github.com/espressif/esp-idf.git ../esp-idf-5.5.3
git -C ../esp-idf-5.5.3 checkout --detach 2c211b236707889e8400c4dc5644dd5c4ee071e0
git -C ../esp-idf-5.5.3 submodule update --init --recursive
../esp-idf-5.5.3/install.sh esp32c3
. ../esp-idf-5.5.3/export.sh

repo_dir="$(pwd -P)"
mkdir -p "$repo_dir/out"
recovery_public_key="$(cat recovery/config/signer-p256.hex)"

idf.py -C firmware -B "$repo_dir/out/application" \
  -DAP_EXPERIMENT_SPLIT_LAYOUT=ON \
  "-DAP_EXPERIMENT_RECOVERY_ROOT=$recovery_public_key" \
  -DAP_PRODUCT_RECOVERY_PREDECESSOR_SHA=57599fd0322dea80059a90573cec4e067ba7421de28242b62d898402d579205e \
  build

idf.py -C recovery -B "$repo_dir/out/recovery" \
  -DAP_EXPERIMENT_SPLIT_LAYOUT=ON \
  "-DAP_EXPERIMENT_RECOVERY_ROOT=$recovery_public_key" \
  build
```

构建生成 `out/application/ai_passport_stage.bin` 和 `out/recovery/ai_passport_rec_stage.bin`。公开仓库提供源码和验签公钥。正式 Recovery OTA 封装需要发行签名，本地构建产物的摘要也可能因构建环境而与正式发行不同。

这组命令对应已采用 [拆分布局](firmware/partitions/recovery-12k-staged.csv) 的卡片。刷写前请核对实物分区布局并备份原有数据。Recovery 工程的 [分区表](recovery/partitions.link.csv) 只供链接使用，刷入它会替换设备实际分区表。出厂固件采用旧布局的卡片需要独立迁移流程。

## 许可证

本项目原创代码采用 MIT 协议。FoloToy BSP 和引导钩子、Opus、Noto Sans SC、canvas-confetti 以及移植的 ESP-IDF 代码保留各自的版权和许可。 [MIT 许可证](LICENSE) · [第三方来源及许可证](THIRD-PARTY.md)
