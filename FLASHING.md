# AI Passport 卡片 USB 刷写

Actions 生成两种独立的 ESP32-C3 镜像，适用于已经采用本项目拆分布局的 8 MiB 测试卡。每个产物含单个镜像、`manifest.json`、`SHA256SUMS`、本说明和许可证。

| 下载项 | 镜像 | 写入范围起点 | 使用条件 |
| --- | --- | --- | --- |
| `ai-passport-application-…` | `application.bin` | `0x10000` | 已采用拆分布局的卡片 |
| `ai-passport-recovery-…` | `recovery.bin` | `0x6c0000` | 已采用拆分布局且两个 Recovery 事务扇区均为空的测试卡 |

已安装签名 Recovery 或有待处理事务的卡片，应通过正常签名 OTA 路径更新 Recovery。直接覆盖 Recovery 镜像会使签名安装记录与实际镜像不一致。出厂旧布局或空白卡需要独立的迁移或初始化流程。

## 核对设备与镜像

在解压后的产物目录操作。安装 `esptool==5.3.1` 后，让卡片进入 ROM 下载模式，按系统实际串口替换 `PORT`。核对输出的芯片、8 MiB Flash、设备身份及安全状态，保留一份完整 Flash 私有备份。以下示例用于未启用 Secure Boot 或 Flash Encryption 的卡片。

```sh
python -m pip install esptool==5.3.1
PORT=/dev/ttyACM0
python -m esptool --chip esp32c3 --port "$PORT" --after no-reset flash-id
python -m esptool --chip esp32c3 --port "$PORT" --after no-reset get-security-info
python -m esptool --chip esp32c3 --port "$PORT" --after no-reset read-flash 0x0 0x800000 card-backup.bin
python - <<'PY'
import hashlib
import json
from pathlib import Path

manifest = json.loads(Path("manifest.json").read_text())
backup = Path("card-backup.bin").read_bytes()
table = manifest["device_partition_table"]
offset = int(table["offset"], 16)
image = manifest["image"]
assert len(backup) == manifest["flash_bytes"], "Incomplete Flash backup"
assert hashlib.sha256(backup[offset:offset + table["bytes"]]).hexdigest() == table["sha256"], "Wrong partition layout"
assert hashlib.sha256(Path(image["file"]).read_bytes()).hexdigest() == image["sha256"], "Wrong image"
if image["file"] == "recovery.bin":
    assert backup[0x2e2000:0x2e4000] == b"\xff" * 0x2000, "Recovery transaction sectors are in use"
print("Flash layout and image verified")
PY
```

## 只写目标分区

核对通过后，在同一张卡上执行对应的两条命令。第一条写入目标镜像并保持下载模式，第二条读回比对镜像后重启。保持设备连接，结束后确认对应固件能够启动。

应用固件：

```sh
python -m esptool --chip esp32c3 --port "$PORT" --after no-reset write-flash 0x10000 application.bin
python -m esptool --chip esp32c3 --port "$PORT" verify-flash 0x10000 application.bin
```

Recovery 测试卡：

```sh
python -m esptool --chip esp32c3 --port "$PORT" --after no-reset write-flash 0x6c0000 recovery.bin
python -m esptool --chip esp32c3 --port "$PORT" verify-flash 0x6c0000 recovery.bin
```
