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
#include <zephyr/kernel.h>
#include <zephyr/init.h>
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

/* Zephyr 启动阶段调用：在 main() 之前完成两路 EP 的 PHY/时钟/复位/LTSSM。 */
static int pcie_ep_sys_init(void)
{
    pcie_ep_init();
    return 0;
}

SYS_INIT(pcie_ep_sys_init, PRE_KERNEL_2, 0);
