/*
 * PCIe0/PCIe1 EP 初始化（Raptor e906）
 *
 * 寄存器来源：
 *   - reg_pipe_sys.h (PIPE_SYS_CFG, 0x90928000)：
 *       PCIE0/1 PCLK/AUX 时钟门控、deglitch/div；
 *       PCIE0/1_REG0  —— BUTTON_RST_N / POWER_UP_RST_N / APP_LTSSM_ENABLE；
 *       PCIE0/1_REG288 —— PERST_N。
 *   - reg_dwc_pcie_dbi_cpcie_usp.h (DBI 0x90000000 / 0x90400000)：
 *       DWC PCIe port logic 位于 DBI + 0x700，GEN2_CTRL_OFF 在
 *       port logic + 0x10C，即 DBI + 0x80C。
 *   - ANA_PIPE 配置块 (0xa0000000) 暂无自动生成的寄存器头文件：
 *       PCIE0/1 PHY 控制寄存器在 +0x40/+0x48，字段见下方定义。
 *
 * 时序与参考序列一致：
 *   PHY 时钟选择 -> PCLK/AUX 时钟门控 -> 逐级释放复位
 *   -> 配置 GEN2_CTRL -> 置 APP_LTSSM_ENABLE。
 *
 * 参考序列里所有 [RMW] 字段都用 REG_FIELD_WR() 实现，只改对应位；
 * 未标 [RMW] 的寄存器按参考值整字写入。
 */
#include <errno.h>
#include <zephyr/kernel.h>
#include <zephyr/init.h>
#include <zephyr/irq.h>
#include <zephyr/sys/printk.h>
#include <stdint.h>

#include "reg_base_addr.h"
#include "reg_pipe_sys.h"
#include "reg_dwc_pcie_dbi_cpcie_usp.h"
#include "field_manipulate.h"

#include "pcie.h"

/* ---- ANA_PIPE PCIe PHY 控制寄存器（0xa0000000 + 0x40/0x48） ---- */
#define ANA_PIPE_PCIE0_PHY_CTRL_ADDR (REG_TOP_SYS_CFG0_ANA_PIPE_BASE + 0x40U)
#define ANA_PIPE_PCIE1_PHY_CTRL_ADDR (REG_TOP_SYS_CFG0_ANA_PIPE_BASE + 0x48U)

/* 字段布局（硬件手册；参考序列里 BUS_WIDTH 保持 0，这里同样不写） */
#define PCIE_PHY_CTRL_CLK_SEL_POS    4U
#define PCIE_PHY_CTRL_CLK_SEL_MASK   0x30U
#define PCIE_PHY_CTRL_CKREF_SRC_POS  6U
#define PCIE_PHY_CTRL_CKREF_SRC_MASK 0xc0U
#define PCIE_PHY_CTRL_RTERM_EN_POS   22U
#define PCIE_PHY_CTRL_RTERM_EN_MASK  0x00400000U

/* GEN2_CTRL_OFF 写入值：AUTO_LANE_FLIP_CTRL_EN=1、NUM_OF_LANES=1 (x1)、
 * FAST_TRAINING_SEQ=0x2c，与参考序列的 0x0001012c 相同 */
#define PCIE_GEN2_CTRL_VAL                                  \
    (FIELD_BUILD(GEN2_CTRL_OFF_AUTO_LANE_FLIP_CTRL_EN, 1) | \
     FIELD_BUILD(GEN2_CTRL_OFF_NUM_OF_LANES, 1) |           \
     FIELD_BUILD(GEN2_CTRL_OFF_FAST_TRAINING_SEQ, 0x2c))

/* PHY 时钟源/参考时钟/终端电阻配置 */
static void pcie_phy_cfg(uint32_t phy_ctrl_addr)
{
    volatile uint32_t *phy_ctrl =
        (volatile uint32_t *)(uintptr_t)phy_ctrl_addr;

    REG_FIELD_WR(*phy_ctrl, PCIE_PHY_CTRL_CLK_SEL, 2);
    REG_FIELD_WR(*phy_ctrl, PCIE_PHY_CTRL_CKREF_SRC, 1);
    REG_FIELD_WR(*phy_ctrl, PCIE_PHY_CTRL_RTERM_EN, 1);
}

static void pcie0_clk_cfg(void)
{
    PIPE_SYS_CFG->PCIE0_PCLK_CLK_CG0_REG = 0x1;
    PIPE_SYS_CFG->PCIE0_AUXCLK_CLK_CG0_REG = 0x1;
    PIPE_SYS_CFG->PCIE0_PCLK_CLK_DEGLITCH_SW2_REG = 0x2;
    PIPE_SYS_CFG->PCIE0_AUXCLK_CLK_DEGLITCH_SW4_REG = 0x1;
    PIPE_SYS_CFG->PCIE0_AUXCLK_CLK_DIV0_DIV4_REG = 0x0;
}

static void pcie1_clk_cfg(void)
{
    PIPE_SYS_CFG->PCIE1_PCLK_CLK_CG0_REG = 0x1;
    PIPE_SYS_CFG->PCIE1_AUXCLK_CLK_CG0_REG = 0x1;
    PIPE_SYS_CFG->PCIE1_PCLK_CLK_DEGLITCH_SW2_REG = 0x2;
    PIPE_SYS_CFG->PCIE1_AUXCLK_CLK_DEGLITCH_SW4_REG = 0x1;
    PIPE_SYS_CFG->PCIE1_AUXCLK_CLK_DIV0_DIV4_REG = 0x0;
}

static void pcie0_release_reset(void)
{
    REG_FIELD_WR(PIPE_SYS_CFG->PCIE0_REG0, PIPE_SYS_PCIE0_BUTTON_RST_N, 0x1);
    k_busy_wait(20);
    REG_FIELD_WR(PIPE_SYS_CFG->PCIE0_REG0, PIPE_SYS_PCIE0_POWER_UP_RST_N, 0x1);
    k_busy_wait(100);
    REG_FIELD_WR(PIPE_SYS_CFG->PCIE0_REG288, PIPE_SYS_PCIE0_PERST_N_REG, 0x1);
}

static void pcie1_release_reset(void)
{
    REG_FIELD_WR(PIPE_SYS_CFG->PCIE1_REG0, PIPE_SYS_PCIE1_BUTTON_RST_N, 0x1);
    k_busy_wait(20);
    REG_FIELD_WR(PIPE_SYS_CFG->PCIE1_REG0, PIPE_SYS_PCIE1_POWER_UP_RST_N, 0x1);
    k_busy_wait(100);
    REG_FIELD_WR(PIPE_SYS_CFG->PCIE1_REG288, PIPE_SYS_PCIE1_PERST_N_REG, 0x1);
}

static void pcie0_enable_ltssm(void)
{
    PCIE0_DBI->usp_pf0_port_logic.GEN2_CTRL_OFF = PCIE_GEN2_CTRL_VAL;
    REG_FIELD_WR(PIPE_SYS_CFG->PCIE0_REG0, PIPE_SYS_PCIE0_APP_LTSSM_ENABLE, 0x1);
}

static void pcie1_enable_ltssm(void)
{
    PCIE1_DBI->usp_pf0_port_logic.GEN2_CTRL_OFF = PCIE_GEN2_CTRL_VAL;
    REG_FIELD_WR(PIPE_SYS_CFG->PCIE1_REG0, PIPE_SYS_PCIE1_APP_LTSSM_ENABLE, 0x1);
}

void pcie0_ep_init(void)
{
    pcie_phy_cfg(ANA_PIPE_PCIE0_PHY_CTRL_ADDR);
    pcie0_clk_cfg();
    pcie0_release_reset();
    pcie0_enable_ltssm();
}

void pcie1_ep_init(void)
{
    pcie_phy_cfg(ANA_PIPE_PCIE1_PHY_CTRL_ADDR);
    pcie1_clk_cfg();
    pcie1_release_reset();
    pcie1_enable_ltssm();
}

void pcie_ep_init(void)
{
    pcie0_ep_init();
    pcie1_ep_init();
}

/* PCIe0/PCIe1 misc_irq（e906 本地中断号） */
#define PCIE0_MISC_IRQ_NUM 205U
#define PCIE1_MISC_IRQ_NUM 213U
#define PCIE_MISC_CTRL_NUM 2U
#define PCIE_MISC_FUNC_NUM 8U

struct pcie_misc_msi_en_cb {
    pcie_misc_msi_en_callback_t cb;
    void *arg;
};

static struct pcie_misc_msi_en_cb
    pcie_misc_msi_en_cbs[PCIE_MISC_CTRL_NUM][PCIE_MISC_FUNC_NUM];

int pcie_misc_register_msi_en_callback(uint32_t pcie_id, uint8_t function,
                                       pcie_misc_msi_en_callback_t cb, void *arg)
{
    if (pcie_id >= PCIE_MISC_CTRL_NUM || function >= PCIE_MISC_FUNC_NUM) {
        return -EINVAL;
    }

    pcie_misc_msi_en_cbs[pcie_id][function].arg = arg;
    pcie_misc_msi_en_cbs[pcie_id][function].cb = cb;

    return 0;
}

/* PCIE0/PCIE1 的 misc 中断寄存器字段布局相同 */
#define PCIE_MISC_CFG_MSI_EN_POS    PIPE_SYS_PCIE0_CFG_MSI_EN_POS
#define PCIE_MISC_MSI_STA_MASK      PIPE_SYS_PCIE0_CFG_MSI_EN_INT_STA_MASK
#define PCIE_MISC_MSI_STA_POS       PIPE_SYS_PCIE0_CFG_MSI_EN_INT_STA_POS
#define PCIE_MISC_MSI_CLR_MASK      PIPE_SYS_PCIE0_CFG_MSI_EN_INT_CLR_MASK
#define PCIE_MISC_MSI_CLR_POS       PIPE_SYS_PCIE0_CFG_MSI_EN_INT_CLR_POS
#define PCIE_MISC_RADM_PM_STA_MASK  PIPE_SYS_PCIE0_RADM_PM_INT_STT_MASK
#define PCIE_MISC_RADM_PM_STA_POS   PIPE_SYS_PCIE0_RADM_PM_INT_STT_POS
#define PCIE_MISC_RADM_PM_CLR_MASK  PIPE_SYS_PCIE0_RADM_PM_INT_CLR_MASK
#define PCIE_MISC_RADM_PM_CLR_POS   PIPE_SYS_PCIE0_RADM_PM_INT_CLR_POS

/*
 * PCIe misc 中断处理，参考 Linux ls_pcie_misc_irq_thread()：
 *  - 读取/清除 CFG_MSI_EN_INT 状态，MSI enable 变化状态位对应 0~7 function
 *  - 读取/清除 RADM_PM_INT 状态，bit0 为 link_req_rst_not
 *  - 读取 CFG_MSI_EN 配置位，打印每个触发 function 的 MSI enable 状态
 */
static void pcie_misc_irq_handle(uint8_t id,
                                 volatile uint32_t *cfg_msi_en_reg,
                                 volatile uint32_t *msi_int_reg,
                                 volatile uint32_t *msi_int_clr_reg,
                                 volatile uint32_t *radm_pm_reg,
                                 volatile uint32_t *radm_pm_clr_reg)
{
    uint32_t msi_status;
    uint32_t radm_pm_status;
    uint32_t cfg_msi_en;
    uint8_t func;

    msi_status = (*msi_int_reg & PCIE_MISC_MSI_STA_MASK) >>
                 PCIE_MISC_MSI_STA_POS;
    if (msi_status != 0U) {
        *msi_int_clr_reg = (msi_status << PCIE_MISC_MSI_CLR_POS) &
                           PCIE_MISC_MSI_CLR_MASK;
    }

    radm_pm_status = (*radm_pm_reg & PCIE_MISC_RADM_PM_STA_MASK) >>
                     PCIE_MISC_RADM_PM_STA_POS;
    if ((radm_pm_status & BIT(0)) != 0U) {
        *radm_pm_clr_reg = (0x1U << PCIE_MISC_RADM_PM_CLR_POS) &
                           PCIE_MISC_RADM_PM_CLR_MASK;
    }

    cfg_msi_en = *cfg_msi_en_reg;
    printk("pcie%u misc irq: cfg_msi_en %x, int status %x\n",
           id, cfg_msi_en, msi_status);

    for (func = 0U; func < PCIE_MISC_FUNC_NUM; func++) {
        if ((msi_status & BIT(func)) != 0U) {
            bool enable = ((cfg_msi_en >> PCIE_MISC_CFG_MSI_EN_POS >> func) &
                           0x1U) != 0U;
            pcie_misc_msi_en_callback_t cb =
                pcie_misc_msi_en_cbs[id][func].cb;

            printk("pcie%u func %u msi_en %u\n", id, func, enable);
            if (cb != NULL) {
                cb(id, func, enable, pcie_misc_msi_en_cbs[id][func].arg);
            }
        }
    }

    if ((radm_pm_status & BIT(0)) != 0U) {
        printk("pcie%u link_req_rst_not_status\n", id);
    }
}

static void pcie0_misc_irq_isr(void)
{
    pcie_misc_irq_handle(0U,
                         &PIPE_SYS_CFG->PCIE0_REG6,
                         &PIPE_SYS_CFG->PCIE0_REG332,
                         &PIPE_SYS_CFG->PCIE0_REG333,
                         &PIPE_SYS_CFG->PCIE0_REG334,
                         &PIPE_SYS_CFG->PCIE0_REG335);
}

static void pcie1_misc_irq_isr(void)
{
    pcie_misc_irq_handle(1U,
                         &PIPE_SYS_CFG->PCIE1_REG6,
                         &PIPE_SYS_CFG->PCIE1_REG332,
                         &PIPE_SYS_CFG->PCIE1_REG333,
                         &PIPE_SYS_CFG->PCIE1_REG334,
                         &PIPE_SYS_CFG->PCIE1_REG335);
}

void pcie_misc_irq_config(void)
{
    /* 使能 misc 中断源：CFG_MSI_EN 变化（8 个 function）与 link_req_rst_not */
    REG_FIELD_WR(PIPE_SYS_CFG->PCIE0_REG332,
                 PIPE_SYS_PCIE0_CFG_MSI_EN_INT_MASK, 0xff);
    REG_FIELD_WR(PIPE_SYS_CFG->PCIE0_REG334,
                 PIPE_SYS_PCIE0_RADM_PM_INT_MASK, 0x1);
    REG_FIELD_WR(PIPE_SYS_CFG->PCIE1_REG332,
                 PIPE_SYS_PCIE1_CFG_MSI_EN_INT_MASK, 0xff);
    REG_FIELD_WR(PIPE_SYS_CFG->PCIE1_REG334,
                 PIPE_SYS_PCIE1_RADM_PM_INT_MASK, 0x1);

    IRQ_CONNECT(PCIE0_MISC_IRQ_NUM, 3, pcie0_misc_irq_isr, NULL, 0);
    irq_enable(PCIE0_MISC_IRQ_NUM);
    IRQ_CONNECT(PCIE1_MISC_IRQ_NUM, 3, pcie1_misc_irq_isr, NULL, 0);
    irq_enable(PCIE1_MISC_IRQ_NUM);
}

/* Zephyr 启动阶段调用：在 main() 之前完成两路 EP 的 PHY/时钟/复位/LTSSM。 */
static int pcie_ep_sys_init(void)
{
    pcie_ep_init();
    return 0;
}

SYS_INIT(pcie_ep_sys_init, PRE_KERNEL_2, 0);
