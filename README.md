# UniXNU-mojito (Lenovo Legion Y900 13 / TB522FU / SM8750P)

联想拯救者 **Y900 13（`TB522FU` / `mojito`，骁龙 8 Elite `SM8750P` + Adreno 830，16+512）** 的 **UniXNU iPadOS 17.7.11 (`21H461`)** 板级移植仓库。

## 硬件参数（来自实机 `/sys/firmware/fdt`）

- **SoC**：Qualcomm SM8750P (`sun` / `soc_id=639`) + Adreno 830 (`0x44050001`)
- **内存**：16 GiB LPDDR5X（8 GiB @ `0x0a00000000` + 5 GiB @ `0x08c0000000` + 低位段）
- **保留内存**：`cmd-db@81c60000`、`smem@81d00000`、`ramoops@c2000000`
- **面板**：BOE NT36536E 38 DVT2（3840×2560，双 DSI + DSC 1.2，120/144/90/60/30 Hz）
- **背光**：双路 `ktz8869a` @ I2C10 (`0x888000`) `0x11` + `ktz8869b` @ I2C11 `0x11`
- **触控 / 手写笔**：Novatek NT36536 SPI (`0xa90000`, reset GPIO 161, IRQ GPIO 162) + Lenovo Tab Pen Plus/Pro
- **无线**：Qualcomm WCN7861 Wi-Fi 7 + 蓝牙
- **音频**：6× AW88461 SmartPA + WCD939x

## 云端编译（GitHub Actions `macos-26`）

1. 将本仓库推到你的 GitHub（公开或私有仓库均可，**切勿提交任何 Apple IPSW 或私密固件**）。
2. 打开仓库的 **Actions → Build Y900 13 (mojito) iPadOS 17.7.11 → Run workflow**。
3. 构建完成后下载 `mojito-ipados-17-m1` artifact（含 `kernel.macho`、`payload.img`、`hardware.dtb`、`build.log`）。
