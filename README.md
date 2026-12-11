# MSFKXM-SM8750-WoA-UEFI (Xiaomi 15 Pro / `haotian`)

基于 [Project-Silicium/Mu-Silicium](https://github.com/Project-Silicium/Mu-Silicium) 的 **Xiaomi 15 Pro (`haotian`, SM8750 / `2410DPN6CC`)** UEFI 移植源码仓库，配套 Windows 驱动仓库见 [MSFKXM-SM8750-WoA](https://github.com/Chengdong-Yu/MSFKXM-SM8750-WoA)。

- 平台包与设备树：`Platforms/Xiaomi/haotianPkg/`、`Resources/Configs/haotian.toml`、`Resources/DTBs/haotian.dtb` / `haotian.dts`
- 辅助工具与文档：[Platforms/Xiaomi/haotianPkg/README.md](Platforms/Xiaomi/haotianPkg/README.md)、[Tools/haotian/README.md](Tools/haotian/README.md)
- 说明：**本仓库不包含预先构建好的 UEFI 镜像（`Mu-haotian.img` / `Build/` / `BootShim.bin`），也不包含需从手机 `uefi_a` 提取的高通私有 `UFSDxe` 固件（`Binaries/haotian/`）**。构建前请先按 [Tools/haotian/README.md](Tools/haotian/README.md) 从设备提取 `UFSDxe.efi` 与 `UFSDxe.depex` 并运行 `python3 Tools/haotian/patch_ufs.py`，然后执行：
  ```sh
  git submodule update --init --recursive
  python3 build_uefi.py -d haotian
  ```

---

# Project Silicium UEFI for ARM64-Based Devices

<!-- ![Banner](https://github.com/Project-Silicium/Mu-Silicium/blob/main/Resources/Pictures/Banner.png) -->

## Description

This Project focuses on Making ARM-Based Devices Boot Operating Systems like Windows or Linux using Custom UEFI Firmware.

## Resources

- [Status](Status.md)
- [Building](Building.md)
- [Guides](https://github.com/Project-Silicium/Guides/blob/main/README.md)
- [Discord Server](https://discord.gg/Dx2QgMx7Sv)

## Frequently asked Questions

### **Is my Device Supported in this Project?**
- To Check if your Device is Supported, Take a Look at the Status Page Referenced in the Section Above.

### **What do I do if my Device isn't Supported in this Project?**
- We made some Guides that Explain How to Port your Device that are Referenced in the Section Above.

## Credits

[Microsoft](https://github.com/microsoft/) for their [Project Mu](https://microsoft.github.io/mu/) which Powers this Project. <br>
[WOA-Project](https://github.com/WOA-Project/) for their [mu_andromeda_platforms](https://github.com/WOA-Project/mu_andromeda_platforms/) which is used as Base for this Project. <br>
[Project Aloha](https://github.com/Project-Aloha/) for their [mu_aloha_platforms](https://github.com/Project-Aloha/mu_aloha_platforms/) which is used as Reference for some SoCs. <br>
[Open Surface RT](https://openrt.gitbook.io/open-surfacert/) for their Help on Tegra Related Stuff.

[sonic011gamer](https://github.com/sonic011gamer/) and [halal-beef](https://github.com/halal-beef/) for their Amazing Work on Exynos Related Stuff.

## License

All code except drivers in `GPLDrivers` & `GPLApplications` & `GPLLibrary` directories are licensed under BSD-2-Clause. <br />
GPL Drivers are licensed under `GPLv2` or later license.
