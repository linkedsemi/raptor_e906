#include "reg_base_addr.h"
#include "reg_cpu0_sys.h"
#include "reg_sha512_type.h"
#include "field_manipulate.h"
#include <assert.h>
#include "raptor.h"
#include <zephyr/irq.h>
#include <zephyr/cache.h>
#include <zephyr/sys/printk.h>

#define LS_SHA512 ((reg_sha512_t *)REG_SHA512_BASE)

#define LS_SHA512_BLOCK_SIZE           (0x80)
__attribute__((aligned(32))) static uint8_t buffer[0x80];
#ifndef MAX_BLOCK_SIZE
#define MAX_BLOCK_SIZE 8
#endif
__attribute__((aligned(32))) static uint8_t temp_sram_buffer[MAX_BLOCK_SIZE*LS_SHA512_BLOCK_SIZE];

static inline bool is_sram_address(uint32_t addr) {
    return ((addr >= 0x10000000 && addr < 0x10140000)
            || (addr >= 0x30000000 && addr < 0x30140000));
}

static uint64_t total_cnt;
static uint32_t buffer_idx;
static bool isFirst;
static uint8_t read_reg_count;


void HAL_SHA384_IRQHandler(void)
{
	if(LS_SHA512->INTR_STT & SHA512_INTR_CALC_END_MASK)
	{
		LS_SHA512->INTR_CLR = LS_SHA512->INTR_STT;
		LS_SHA512->INTR_MSK = 0x0;
	}
}

#define SHA512_WAIT_TIMEOUT 20000000U

static void block_calculate(uint32_t addr, uint32_t block_number)
{
    uint32_t timeout;

    for (timeout = 0U; timeout < SHA512_WAIT_TIMEOUT; timeout++) {
        if ((LS_SHA512->STATUS & 0x1) != 0U) {
            break;
        }
    }
    if (timeout == SHA512_WAIT_TIMEOUT) {
        printk("sha384: not ready (STATUS=0x%x CTRL=0x%x)\n",
               (unsigned int)LS_SHA512->STATUS,
               (unsigned int)LS_SHA512->CTRL);
        return;
    }

    REG_FIELD_WR(LS_SHA512->CTRL, SHA512_CTRL_BLOCK_NUM, (block_number - 1));
    LS_SHA512->ADDR = addr & (~BIT(29));
    assert(((uint32_t)addr % 4) == 0);
    sys_cache_data_flush_range((void *)addr, block_number*LS_SHA512_BLOCK_SIZE);
    // Hardware requirements include 610 and 810 development boards :
    // 1.irq_disable, 2.start, 3.intr_clr, 4.irq_enable, 5.intr_mask
    irq_disable(CPU_SHA512_IRQn);

    if (isFirst)
    {
        REG_FIELD_WR(LS_SHA512->CTRL, SHA512_CTRL_INIT_CALC, 1);
        REG_FIELD_WR(LS_SHA512->CTRL, SHA512_CTRL_START, 1);
        isFirst = false;
    }
    else
    {
        REG_FIELD_WR(LS_SHA512->CTRL, SHA512_CTRL_INIT_CALC ,0);
        REG_FIELD_WR(LS_SHA512->CTRL, SHA512_CTRL_START, 1);
    }

    LS_SHA512->INTR_CLR = SHA512_INTR_DMA_END_MASK | SHA512_INTR_CALC_END_MASK;

    irq_enable(CPU_SHA512_IRQn);

    LS_SHA512->INTR_MSK = SHA512_INTR_CALC_END_MASK;

    for (timeout = 0U; timeout < SHA512_WAIT_TIMEOUT; timeout++) {
        if ((LS_SHA512->STATUS & 0x8) != 0U) {
            return;
        }
    }

    printk("sha384: calc timeout (addr=0x%x blk=%u STATUS=0x%x INTR=0x%x CTRL=0x%x)\n",
           (unsigned int)addr, (unsigned int)block_number,
           (unsigned int)LS_SHA512->STATUS,
           (unsigned int)LS_SHA512->INTR_STT,
           (unsigned int)LS_SHA512->CTRL);
}

void HAL_SHA512_Init(void)
{
	REG_FIELD_WR(CPU0_SYS_CFG -> CPU0_SYS_CFG_REG1, CPU0_SYS_SHA512_AHB_CLK_CLK_CG0_14, 0x0);
	CPU0_SYS_CFG -> CPU0_SYS_CRG_CPU0_SYS_AHB_CLK_TOP_RST_N_REG0_CLR = 0x4000;
	CPU0_SYS_CFG -> CPU0_SYS_CRG_CPU0_SYS_AHB_CLK_TOP_RST_N_REG0 = 0x4000;
	REG_FIELD_WR(CPU0_SYS_CFG -> CPU0_SYS_CFG_REG1, CPU0_SYS_SHA512_AHB_CLK_CLK_CG0_14, 0x1);
	IRQ_CONNECT(CPU_SHA512_IRQn, 3, HAL_SHA384_IRQHandler, NULL, 0);
	irq_enable(CPU_SHA512_IRQn);
}

void HAL_SHA384_Init(void)
{
	isFirst = true;
	read_reg_count = 12;
	LS_SHA512->CTRL = 0x8;
}

void linkedsemi_sha512_update(const unsigned char *input, size_t ilen)
{
    total_cnt += ilen;

    if (ilen) {
        if (buffer_idx) {
            if ((ilen + buffer_idx) < LS_SHA512_BLOCK_SIZE) {
                memcpy(buffer + buffer_idx, input, ilen);
                buffer_idx += ilen;
				return;
            } else {
                uint32_t wr_len = LS_SHA512_BLOCK_SIZE - buffer_idx;
                memcpy((uint8_t *)buffer + buffer_idx, input, wr_len);
                block_calculate((uint32_t)buffer, 1);
                buffer_idx = 0;
                ilen -= wr_len;
                input += wr_len;
            }
        }
    }

    uint32_t block_number = ilen / LS_SHA512_BLOCK_SIZE;
    if (block_number) {
        if ((uint32_t)input % 4) {
            for (uint32_t i = 0; i < block_number / MAX_BLOCK_SIZE; i++) {
                memcpy(temp_sram_buffer, input, sizeof(temp_sram_buffer));
                block_calculate((uint32_t)temp_sram_buffer, MAX_BLOCK_SIZE);
                input += sizeof(temp_sram_buffer);
            }
            if (block_number % MAX_BLOCK_SIZE) {
                memcpy(temp_sram_buffer, input, (block_number % MAX_BLOCK_SIZE) * LS_SHA512_BLOCK_SIZE);
                block_calculate((uint32_t)temp_sram_buffer, block_number % MAX_BLOCK_SIZE);
                input += (block_number % MAX_BLOCK_SIZE) * LS_SHA512_BLOCK_SIZE;
            }
        }else{
            block_calculate((uint32_t)input, block_number);
            input += block_number * LS_SHA512_BLOCK_SIZE;
        }
    }

    if (ilen % LS_SHA512_BLOCK_SIZE) {
        memcpy((uint8_t *)buffer, input, ilen % LS_SHA512_BLOCK_SIZE);
        buffer_idx = ilen % LS_SHA512_BLOCK_SIZE;
    }
}

void HAL_SHA384_Update(const unsigned char *input, size_t ilen)
{
    if (is_sram_address((uint32_t)input) && ((uint32_t)input % 4) == 0) {
        linkedsemi_sha512_update(input, ilen);
    } else {
        uint8_t *current = (uint8_t *)input;
        uint32_t remain = ilen % sizeof(temp_sram_buffer);

        for(uint32_t blk = 0; blk < (ilen / sizeof(temp_sram_buffer)); blk++) {
            memcpy(temp_sram_buffer, current, sizeof(temp_sram_buffer));
            linkedsemi_sha512_update(temp_sram_buffer, sizeof(temp_sram_buffer));
            current += sizeof(temp_sram_buffer);
        }
        if (remain) {
            memcpy(temp_sram_buffer, current, remain);
            linkedsemi_sha512_update(temp_sram_buffer, remain);
        }
    }
}


void HAL_SHA384_Final(unsigned char *output)
{
    uint8_t *p_buffer = (uint8_t *)buffer;
    uint64_t bit_cnt = total_cnt * 8;
    p_buffer[buffer_idx++] = 0x80;
    if (buffer_idx == LS_SHA512_BLOCK_SIZE)
    {
        block_calculate((uint32_t)buffer, 1);
        buffer_idx = 0;
    }

    while (buffer_idx != (LS_SHA512_BLOCK_SIZE - 0x10))
    {
        p_buffer[buffer_idx++] = 0x0;
        if (buffer_idx == LS_SHA512_BLOCK_SIZE)
        {
            block_calculate((uint32_t)buffer, 1);
            buffer_idx = 0;
        }
    }
    memset(&p_buffer[buffer_idx], 0x0, 8);
    buffer_idx += 8;

    for (uint8_t i = 0; i < 8; i++)
    {
        p_buffer[buffer_idx + (7 - i)] = (uint8_t)(bit_cnt >> (8 * i));
    }
    buffer_idx += 8;
    block_calculate((uint32_t)buffer, 1);
    for (uint8_t j = 0; j < read_reg_count; j++)
    {
        uint32_t in = LS_SHA512->DIGEST[15 - j];
        *output++ = in >> 24;
        *output++ = in >> 16;
        *output++ = in >> 8;
        *output++ = in;
    }
    buffer_idx = 0;
    total_cnt = 0;
}