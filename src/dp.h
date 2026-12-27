#ifndef DP_H_
#define DP_H_

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Prepare clocks, select the VPN input, initialize the DP PHY/DPTX and arm
 * the DPTX HPD_EVENT interrupt. This does not require a connected sink.
 */
int dp_prepare(unsigned vpn);

/* Train the main link after HPD_EVENT reports that a sink is connected. */
int dp_link_start(void);

/* Stop the main stream and leave the DPTX/PHY armed for the next HPD_EVENT. */
void dp_link_stop(void);

/* Return the current raw HPD state. */
int dp_hpd_present(void);

/*
 * Read and clear DPTX interrupt status.
 * Return 1 for HPD present, 0 for HPD absent, or -1 when the interrupt was
 * not an HPD_EVENT.
 */
int dp_hpd_event_ack(void);

#ifdef __cplusplus
}
#endif

#endif /* DP_H_ */
