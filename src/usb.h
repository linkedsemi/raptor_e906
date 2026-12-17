#ifndef USB_INIT_H_
#define USB_INIT_H_

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * USB300/USB301 host（DWC3 xHCI，USB0 0x94000000 / USB1 0x94100000）初始化。
 *
 * 前提：PLL 与各子系统 APB/AXI 时钟已配置（boot_ram 的 pll_demo 已打开
 * USB300/USB301 相关时钟门控），PCIe0/PCIe1 EP 已初始化
 * （ADDR_HIGH2BIT_XOR_USB0/USB1 用于 USB AXI 访问 PCIe 地址空间）。
 *
 * 每个通道对应同一组参考 devmem 序列：
 *   PERIPH_SYS_CFG 时钟门控/OTG/HOST/OTHER/PIPE/AXI XOR 配置，
 *   DWC3 GCTL 切 host 模式，ANA_PERIPH USB PHY 模式配置。
 */
void usb300_init(void);
void usb301_init(void);

/*
 * 配置 USB200/201/300/301 的 UTMI 时钟源与 USB20_UTMI_SEL 的
 * u2phy0/1/2 控制器路由；若设备树定义了 pcie2usbhost0 别名，还通过别名
 * 节点找到 pcie_ep 控制器设备，为其 USB host function 设置 outbound ATU，
 * 然后初始化 USB300 host；若未定义该别名则跳过 ATU 与 USB300 host 初始化。
 */
void usb_init(void);

#ifdef __cplusplus
}
#endif

#endif /* USB_INIT_H_ */
