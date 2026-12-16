#ifndef MAIN_MSG_H_
#define MAIN_MSG_H_

#include <stdbool.h>
#include <stdint.h>
#include <zephyr/kernel.h>

#ifdef __cplusplus
extern "C" {
#endif

enum main_msg_type {
    MAIN_MSG_RST_C908 = 0,
    MAIN_MSG_PCIE_MSI_EN,
};

struct main_msg {
    uint8_t type;
    uint8_t pcie_id;
    uint8_t function;
    bool enable;
};

extern struct k_msgq main_msgq;

#ifdef __cplusplus
}
#endif

#endif /* MAIN_MSG_H_ */
