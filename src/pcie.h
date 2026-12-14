#ifndef PCIE_EP_INIT_H_
#define PCIE_EP_INIT_H_

#ifdef __cplusplus
extern "C" {
#endif

/*
 * PCIe0/PCIe1 EP 初始化。
 *
 * 前提：PLL 与各子系统 APB 时钟已配置（e906 main() 的 step1 已完成），
 * 且 DDR 已完成训练（PCIe EDMA 可能访问 DDR/SRAM）。
 *
 * pcie_ep_init() 只是依次调用 pcie0_ep_init() 和 pcie1_ep_init()。
 */
void pcie_ep_init(void);

/* 单路初始化：PHY 配置 -> PCLK/AUX 时钟 -> 释放复位 -> 启动 LTSSM */
void pcie0_ep_init(void);
void pcie1_ep_init(void);

#ifdef __cplusplus
}
#endif

#endif /* PCIE_EP_INIT_H_ */
