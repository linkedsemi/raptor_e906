# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(c908_boot)

# 固件 bin 不内嵌：boot.itb（opensbi/u-boot-nodtb/zsb/u-boot.dtb，约 620KB）
# 超出 e906 SRAM，由外部烧录器/JTAG 直接写入 flash 0x20000。
target_sources(app PRIVATE
  src/main.c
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

# main.c 调用 CSI 的 csi_dcache_invalid_range()（模块 hal/linkedsemi 提供的
# 既有接口），其内部是 T-Head CMO 指令，需要 -march 带 xtheadcmo 才会展开。
# 只对 main.c 打开，Zephyr 和其它应用源文件仍按 rv32imafdc 编译。

# 当前注释掉：main.c 按 rv32imafdc 编译，csi_dcache_invalid_range() 内部
# 的 dcache.ipa 展开为空，调用退化为两次 fence，cache 作废不生效；
# 此时依靠 itb_meta 的 __noinit + 32 字节对齐方案。
# 确认 e906 硬件支持 xtheadcmo 后取消注释即可启用。
set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/src/main.c PROPERTIES
 COMPILE_OPTIONS "-march=rv32imafdc_xtheadcmo"
)

# fit_verify.c 里的 csi_dcache_clean_range() 同样依赖 xtheadcmo（否则展开为空）。
# SHA 引擎通过 DMA 读物理 SRAM，START 前必须把 CPU 写进 buffer 的脏行写回。
set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/src/sha384.c PROPERTIES
 COMPILE_OPTIONS "-march=rv32imafdc_xtheadcmo"
)

# boot_ram 常驻区（0x500000）提供的 flash 读函数：绝对地址在 ld 片段里指定
zephyr_ld_options("-T ${CMAKE_CURRENT_SOURCE_DIR}/boot_ram_syms.ld")

# secure boot 镜像（0x400000 区）提供的 OTBN SM3/SHA384
zephyr_ld_options("-T ${CMAKE_CURRENT_SOURCE_DIR}/secureboot_syms.ld")
