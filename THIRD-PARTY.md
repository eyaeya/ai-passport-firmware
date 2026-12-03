# 第三方源码与资源

| 组件 | 固定来源 | 许可与使用 |
| --- | --- | --- |
| AI Passport BSP | [FoloToy/ai-passport @ 006c227](https://github.com/FoloToy/ai-passport/tree/006c2279852e352a8433b2c21e5e09be2ca36f77) | [MIT](firmware/LICENSE.upstream)。用于卡片外设驱动，保留了上游引脚和硬件初始化，并调整音频读写、功耗与显示路径。 |
| 引导钩子与 Recovery 基础代码 | [FoloToy/ai-passport-miniapp-installer @ 127c56b](https://github.com/FoloToy/ai-passport-miniapp-installer/tree/127c56bc97b7ea85bf4bfd2b52ce4e2d80a30566) | MIT。引导钩子和 Recovery 分别保留上游许可证。Recovery 增加蓝牙会话、应用镜像上传和写后校验。 [引导钩子](firmware/bootloader_components/recovery_boot_hook/LICENSE) · [Recovery](recovery/LICENSE.upstream) |
| Opus 1.5.2 | [Xiph.Org 源码包](https://downloads.xiph.org/releases/opus/opus-1.5.2.tar.gz) | [BSD 条款及专利条款](firmware/components/opus/src/COPYING)。用于固定点音频编码与解码。源码包 SHA-256 为 `65c1d2f78b9f2fb20082c38cbe47c951ad5839345876e46941612ee87f9a7ce1`。 |
| Noto Sans SC Regular Sans2.004 | [Noto CJK Sans2.004](https://github.com/notofonts/noto-cjk/tree/Sans2.004) | [SIL OFL 1.1](firmware/components/ap_ui/fonts/OFL.txt)。应用使用从上游字体提取的位图子集。 [来源和生成参数](firmware/components/ap_ui/fonts/source.json) |
| canvas-confetti 1.9.4 | [catdad/canvas-confetti @ 5f77cde](https://github.com/catdad/canvas-confetti/tree/5f77cdeb0b9f6b69558e8369c63071fc9415f842) | [ISC](firmware/components/ap_ui/LICENSE.confetti)。粒子动画参数用于卡片的定点实现。 |
| ESP-IDF 5.5.3 证书包读取器 | [Espressif @ 2c211b2](https://github.com/espressif/esp-idf/tree/2c211b236707889e8400c4dc5644dd5c4ee071e0) | [Apache-2.0](recovery/ports/LICENSE.mbedtls)。Recovery 使用移植的证书读取器。 |
| ESP-IDF 托管组件 | [依赖锁文件](firmware/dependencies.lock) | 构建时从 ESP Component Registry 获取，遵循各组件许可证。 |
