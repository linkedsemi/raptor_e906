/*
 * Raptor boot_ram 常驻在 SRAM 0x500000..0x501FFF
 * （Zephyr 的 lsraptor.dtsi 已把 sram0 移到 0x502000）。
 *
 * 符号地址取自 boot_ram 的构建结果
 * （LS_SDK bootloader/boot_ram/raptor/build/raptor/boot_ram.map）。
 * 应用通过绝对符号访问，不链接第二份实现。
 */

/* boot_ram 的状态标志（.bss）：由 boot_ram 启动时按 pin/OTP 设置 */
secure_mode              = 0x00501ffc;
ali_mode                 = 0x00501ffd;

/* SSI 读函数指针（.bss）：boot_ram 启动时填充 */
ssi_read_init   = 0x00501ff0;
ssi_read_deinit = 0x00501ff4;
ssi_read_async  = 0x00501ff8;
