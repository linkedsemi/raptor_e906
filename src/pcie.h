#ifndef PCIE_EP_INIT_H_
#define PCIE_EP_INIT_H_

#include <zephyr/device.h>
#include <stdbool.h>
#include <stdint.h>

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

/* 注册 PCIe0(IRQ 205)/PCIe1(IRQ 213) misc_irq 并处理 MSI enable/link 复位事件 */
void pcie_misc_irq_config(void);

/*
 * cfg_msi_en 中断回调：host 修改某个 function 的 MSI enable 时触发。
 * pcie_id：0 = PCIe0，1 = PCIe1；function：0~7；enable：MSI enable 状态。
 */
typedef void (*pcie_misc_msi_en_callback_t)(uint8_t pcie_id, uint8_t function,
                                            bool enable, void *arg);

/*
 * 注册指定 PCIe 控制器的 function 的 cfg_msi_en 回调；cb 为 NULL 表示取消注册。
 * 返回 0 成功，-EINVAL 参数非法（pcie_id > 1 或 function > 7）。
 */
int pcie_misc_register_msi_en_callback(uint32_t pcie_id, uint8_t function,
                                       pcie_misc_msi_en_callback_t cb, void *arg);

/*
 * 为指定 PCIe EPC 的 function 注册 MSI 上下文和 cfg_msi_en 回调。
 * msi_data/msi_addr 指向保存 MSI data 和地址的目标位置。
 * 返回 0 成功，-EINVAL 参数非法。
 */
int pcie_msi_en_register(const struct device *epc, uint8_t function,
                         uint32_t *msi_data, uint32_t *msi_addr);

/*
 * 处理 PCIe function 的 cfg_msi_en 变化：
 * enable=1 映射 host MSI 页并更新注册的 MSI data/address；
 * enable=0 解除映射。
 */
void pcie_msi_en_process(uint32_t pcie_id, uint8_t function, bool enable);

#ifdef __cplusplus
}
#endif

#endif /* PCIE_EP_INIT_H_ */
