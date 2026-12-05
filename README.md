# QcomWcn7850

> [!CAUTION]
> **分发声明：请勿将本项目及其发布文件发布或转载至酷安，严禁使用任何中国的网盘进行分发。**

Qualcomm WCN7850 PCIe Wi-Fi 7 (6E) and UART14 Bluetooth 5.3 kernel drivers (`QcomWcn7850.inf`, `QcomBt7850.inf`, v2.1.0) for Windows 11 ARM64 on Xiaomi Pad 6S Pro (`sheng`).

## Contents

- **Wi-Fi 7 PCIe Bring-Up** (`src/QcomWcn7850.c`, `src/MhiBoot.c`, `src/QcomRpmh.c`, `src/WifiPcieTables.h`):
  - RPMh power rails, PCIe0 / GICv2m MSI bring-up, and MHI firmware boot for WCN7850
- **Bluetooth 5.3 UART14 Bring-Up** (`src/QcomBt7850.c`, `QcomBt7850.inf`):
  - Hardened UART14 HCI transport bring-up for WCN7850 Bluetooth

Part of [`SharkyWoA/SharkyWoA-sheng`](https://github.com/SharkyWoA/SharkyWoA-sheng).

## License

This project is free software: you can redistribute it and/or modify it under the terms of the **GNU Affero General Public License** as published by the Free Software Foundation, either **version 3** of the License, or (at your option) any later version (`AGPL-3.0-or-later`).

This program is distributed in the hope that it will be useful, but **WITHOUT ANY WARRANTY**; without even the implied warranty of **MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE**. See the [LICENSE](LICENSE) file for the full GNU Affero General Public License v3.0 text.
