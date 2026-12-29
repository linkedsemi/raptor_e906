# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(c908_boot)

# 固件 bin 不内嵌：boot.itb（opensbi/u-boot-nodtb/zsb/u-boot.dtb，约 620KB）
# 超出 e906 SRAM，由外部烧录器/JTAG 直接写入 flash 0x20000。
target_sources(app PRIVATE
  src/main.c
  src/pcie.c
  src/usb.c
  src/pcie_vhub.c
  src/dp.c
  src/vpn.c
  ddrmc_init/ddrmc_init.c
  ddrmc_init/ddrmc_init_train.c
  ddrmc_init/ddrmc_common.c
  ddrmc_init/ddrmc_ddr4_tmg_cfg.c
  src/sha384.c
)

# libfdt：从 U-Boot scripts/dtc/libfdt 裁剪出的只读解析部分（FIT/ITB 解析用）。
# 需要写树（fdt_setprop 等）时再把 fdt_rw.c/fdt_sw.c/fdt_wip.c 加进来。
target_sources(app PRIVATE
  libfdt/fdt.c
  libfdt/fdt_ro.c
  libfdt/fdt_check.c
  libfdt/fdt_strerror.c
)

# FIT configuration 验签：U-Boot 的 fdt_region 区域算法。
# 哈希调用 secure boot 镜像的 OTBN SM3/SHA-384；验签实现见 src/fit_verify.c。
target_sources(app PRIVATE
  src/fit_verify.c
  uboot_fit/fdt_region.c
)

target_include_directories(app PRIVATE
  ddrmc_init
  libfdt
  uboot_fit
)

# boot_ram 常驻区（0x500000）提供的 flash 读函数：绝对地址在 ld 片段里指定
zephyr_ld_options("-T ${CMAKE_CURRENT_SOURCE_DIR}/boot_ram_syms.ld")

# secure boot 镜像（0x400000 区）提供的 OTBN SM3/SHA384
zephyr_ld_options("-T ${CMAKE_CURRENT_SOURCE_DIR}/secureboot_syms.ld")
