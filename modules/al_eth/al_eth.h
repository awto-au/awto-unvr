/* al_eth.h: AnnapurnaLabs Unified 1GbE and 10GbE ethernet driver header.
 *
 * Copyright (c) 2013 AnnapurnaLabs
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation.
 */

#ifndef AL_ETH_H
#define AL_ETH_H

#include <linux/interrupt.h>
#include <linux/timer.h>
#include <linux/netdevice.h>
#include <linux/etherdevice.h>
#include <linux/skbuff.h>
#include <linux/inetdevice.h>
#include <net/page_pool/helpers.h>

#include "kcompat.h"

#include "al_hal_eth.h"
#include "al_hal_udma_iofic.h"
#include "al_hal_udma_debug.h"
#include "al_serdes.h"
#include "al_serdes_phy.h"
#include "al_init_eth_lm.h"

/* BIT() is provided by <linux/bits.h> included via kernel headers */

struct device_node;
struct al_eth_phylink;
struct devlink;
struct devlink_health_reporter;

enum board_t {
	ALPINE_INTEGRATED = 0,
	ALPINE_NIC = 1,
	ALPINE_NIC_V2_10 = 2,
	ALPINE_NIC_V2_25 = 3,
	ALPINE_NIC_V2_25_DUAL = 4,
};

enum al_eth_direction {
	AL_ETH_TX,
	AL_ETH_RX
};

#define PCI_VENDOR_ID_ANNAPURNA_LABS	0x1c36
#define PCI_DEVICE_ID_AL_ETH		0x0001
#define PCI_DEVICE_ID_AL_ETH_ADVANCED	0x0002

#define AL_ETH_MAX_HW_QUEUES	4
#define AL_ETH_NUM_QUEUES	4
#define AL_ETH_MAX_MSIX_VEC	(1 + 2 * AL_ETH_MAX_HW_QUEUES)

#define AL_ETH_DEFAULT_TX_SW_DESCS	(2*512)
#define AL_ETH_DEFAULT_TX_HW_DESCS	(2*512)
#define AL_ETH_DEFAULT_RX_DESCS		(2*512)

#if ((AL_ETH_DEFAULT_TX_SW_DESCS / 4) < (MAX_SKB_FRAGS + 2))
#define AL_ETH_TX_WAKEUP_THRESH		(AL_ETH_DEFAULT_TX_SW_DESCS / 4)
#else
#define AL_ETH_TX_WAKEUP_THRESH		(MAX_SKB_FRAGS + 2)
#endif
#define AL_ETH_DEFAULT_SMALL_PACKET_LEN		(128 - NET_IP_ALIGN)
#define AL_ETH_HEADER_COPY_SIZE			(128 - NET_IP_ALIGN)

#define AL_ETH_DEFAULT_MAX_RX_BUFF_ALLOC_SIZE 1536
/*
 * minimum the buffer size to 600 to avoid situation the mtu will be changed
 * from too little buffer to very big one and then the number of buffer per
 * packet could reach the maximum AL_ETH_PKT_MAX_BUFS
 */
#define AL_ETH_DEFAULT_MIN_RX_BUFF_ALLOC_SIZE 600
#define AL_ETH_DEFAULT_FORCE_1000_BASEX AL_FALSE

#define AL_ETH_DEFAULT_LINK_POLL_INTERVAL 500
#define AL_ETH_FIRST_LINK_POLL_INTERVAL 1

#define AL_ETH_NAME_MAX_LEN	20
#define AL_ETH_IRQNAME_SIZE	40

#define AL_ETH_DEFAULT_MDIO_FREQ_KHZ	2500

#define AL_ETH_MIN_MTU			68
#define AL_ETH_MAX_MTU			9216

#define AL_ETH_INTR_MODERATION_RESOLUTION   1 /* equivalent to ~1us in Alpine v2 */

#define AL_ETH_INTR_NO_INTERVAL            0
#define AL_ETH_INTR_NO_INTERVAL_USECS      0
#define AL_ETH_INTR_NO_INTERVAL_PKTS       4
#define AL_ETH_INTR_NO_INTERVAL_BYTES      4*1024

#define AL_ETH_INTR_LOWEST_USECS           0

#define AL_ETH_INTR_LOWEST_PKTS            3
#define AL_ETH_INTR_LOWEST_BYTES           2*1524

#define AL_ETH_INTR_LOW_USECS              32

#define AL_ETH_INTR_LOW_PKTS               12
#define AL_ETH_INTR_LOW_BYTES              16*1024

#define AL_ETH_INTR_MID_USECS              80

#define AL_ETH_INTR_MID_PKTS               48
#define AL_ETH_INTR_MID_BYTES              64*1024

#define AL_ETH_INTR_HIGH_USECS             128

#define AL_ETH_INTR_HIGH_PKTS              96
#define AL_ETH_INTR_HIGH_BYTES             128*1024

#define AL_ETH_INTR_HIGHEST_USECS          192

#define AL_ETH_INTR_HIGHEST_PKTS           128
#define AL_ETH_INTR_HIGHEST_BYTES          192*1024

/*
 * TX was 196us. With adaptive moderation enabled by default, the adaptive
 * engine's AL_ETH_TX branch is never actually called - al_eth_update_intr_
 * moderation() has exactly one call site, inside al_eth_rx_poll(), hardcoded
 * to AL_ETH_RX. So this "initial" value was in fact PERMANENT: every TX
 * completion interrupt deferred 196us forever (~5100 completion batches/sec/
 * queue) while RX ran unmoderated at 0us. Every packet sets
 * AL_ETH_TX_FLAGS_INT, so there is no xmit_more batching to absorb it, and
 * TCP's send window collapses - which is why TX was broken at EVERY offered
 * rate (~2 Mbit/s even when asked for 100 Mbit) while RX on the same port
 * did 7.71 Gbit/s. Matching RX's 0 until the adaptive TX path is properly
 * wired up (which also needs the quadratic tx_ring->packets/bytes
 * accumulation inside al_eth_tx_poll()'s loop fixed first, or moderation
 * immediately ratchets to HIGHEST).
 */
#define AL_ETH_INTR_INITIAL_TX_INTERVAL_USECS		0
#define AL_ETH_INTR_INITIAL_RX_INTERVAL_USECS		0

struct al_eth_irq {
	irq_handler_t	handler;
	void		*data;
	unsigned int	vector;
	u8		requested;
	cpumask_t	affinity_hint_mask;
	char		name[AL_ETH_IRQNAME_SIZE];
};

struct al_eth_napi {
	struct napi_struct	napi		____cacheline_aligned;
	struct al_eth_adapter	*adapter;
	unsigned int qid;
};

enum al_eth_intr_moderation_level {
	AL_ETH_INTR_MODERATION_LOWEST = 0,
	AL_ETH_INTR_MODERATION_LOW,
	AL_ETH_INTR_MODERATION_MID,
	AL_ETH_INTR_MODERATION_HIGH,
	AL_ETH_INTR_MODERATION_HIGHEST,
	AL_ETH_INTR_MAX_NUM_OF_LEVELS,
};

struct al_eth_intr_moderation_entry {
	unsigned int intr_moderation_interval;
	unsigned int packets_per_interval;
	unsigned int bytes_per_interval;
};

struct al_eth_tx_buffer {
	struct sk_buff *skb;
	struct al_eth_pkt hal_pkt;
	unsigned int	tx_descs;
};

struct al_eth_rx_buffer {
	struct sk_buff *skb;
	struct page *page;
	unsigned int page_offset;
	u8 *data;
	unsigned int data_size;
	DEFINE_DMA_UNMAP_ADDR(dma);
	struct al_buf	al_buf;
};

#define AL_ETH_RX_OFFSET	NET_SKB_PAD + NET_IP_ALIGN

struct al_eth_stats_tx {
	u64 packets;
	u64 bytes;
	u64 dropped;		/* skbs the driver discarded; sum of the four below */
	u64 pad_err;		/* eth_skb_pad() failed */
	u64 dma_mapping_err;	/* head or frag DMA mapping failed */
	u64 csum_err;		/* checksum/TSO setup failed */
	u64 frag_err;		/* more frags than the descriptor limit */
	u64 vector_stalls;	/* watchdog re-polled a masked vector with no poll pending */
	u64 vector_repolls;	/* poll re-scheduled itself: completions pending after unmask (#418) */
};

struct al_eth_stats_rx {
	u64 packets;
	u64 bytes;
	u64 skb_alloc_fail;
	u64 dma_mapping_err;
	u64 small_copy_len_pkt;
	u64 dropped;		/* completions flagged in error, discarded */
	u64 refill_fail;	/* rx_poll left the ring short of buffers */
	u64 empty_ring;		/* watchdog found the ring empty and kicked NAPI */
	u64 vector_stalls;	/* watchdog re-polled a masked vector with no poll pending */
	u64 vector_repolls;	/* poll re-scheduled itself: completions pending after unmask (#418) */
};

struct al_eth_ring {
	struct device *dev;
	struct napi_struct	*napi;
	struct page_pool *page_pool; /* RX only - NULL on tx_ring */
	struct al_eth_pkt hal_pkt; /* used to get rx packets from hal */
	struct al_udma_q *dma_q; /* udma queue handler */
	u16 next_to_use;
	u16 next_to_clean;
	u32 __iomem *unmask_reg_offset; /* the offset of the interrupt unmask register */
	u32	unmask_val; /* the value to write to the above register to
			     * unmask the interrupt of this ring
			     */
	/* need to use union here */
	struct al_eth_meta_data hal_meta;
	struct al_eth_tx_buffer *tx_buffer_info; /* contex of tx packet */
	struct al_eth_rx_buffer *rx_buffer_info; /* contex of rx packet */
	int	sw_count; /* number of tx/rx_buffer_info's entries */
	int	hw_count; /* number of hw descriptors */
	size_t	descs_size; /* size (in bytes) of hw descriptors */
	size_t	cdescs_size; /* size (in bytes) of hw completion descriptors, used
			 for rx */
	enum al_eth_intr_moderation_level moderation_table_indx; /* interrupt coalescing */
	unsigned int smoothed_interval;
	/** Adaptive packets & bytes thresholds for interrupt moderation */
	unsigned int packets;
	unsigned int bytes;

	struct net_device *netdev;
	struct al_udma_q_params	q_params;
	u8 empty_rx_queue;	/* RX only: consecutive empty looks by the watchdog */
	u16 tx_comp_carry;	/* acked tx descs of a packet not yet whole (#379) */
	u8 stuck_ticks;		/* consecutive watchdog ticks: vector masked, NAPI idle */

	struct u64_stats_sync syncp;
	union {
		struct al_eth_stats_tx tx_stats;
		struct al_eth_stats_rx rx_stats;
	};
};


#define AL_ETH_TX_RING_IDX_NEXT(tx_ring, idx) (((idx) + 1) & (AL_ETH_DEFAULT_TX_SW_DESCS - 1))

#define AL_ETH_RX_RING_IDX_NEXT(rx_ring, idx) (((idx) + 1) & (AL_ETH_DEFAULT_RX_DESCS - 1))
/* RX-empty watchdog, same shape as ena_timer_service()/check_for_empty_rx_ring():
 * look once a second; a ring empty on EMPTY_RX_REFILL looks in a row (3 s) gets
 * its NAPI scheduled so rx_poll refills it. Expiry action: kick + count. */
#define AL_ETH_RX_WATCHDOG_PERIOD	HZ
/* mgmt handler: max A/B drain passes; a cause storm must not pin the CPU in hardirq */
#define AL_ETH_MGMT_DRAIN_PASSES	4
/* 2 ticks of HZ: the masked/not-scheduled window is ns, a lost wakeup persists */
#define AL_ETH_STUCK_VECTOR_TICKS	2
#define AL_ETH_EMPTY_RX_REFILL		3

#define AL_ETH_RX_RING_IDX_ADD(rx_ring, idx, n) (((idx) + (n)) & (AL_ETH_DEFAULT_RX_DESCS - 1))

/* flow control configuration */
#define AL_ETH_FLOW_CTRL_RX_FIFO_TH_HIGH	0x160
#define AL_ETH_FLOW_CTRL_RX_FIFO_TH_LOW		0x90
#define AL_ETH_FLOW_CTRL_QUANTA			0xffff
#define AL_ETH_FLOW_CTRL_QUANTA_TH		0x8000

#define AL_ETH_FLOW_CTRL_AUTONEG  BIT(0)
#define AL_ETH_FLOW_CTRL_RX_PAUSE BIT(1)
#define AL_ETH_FLOW_CTRL_TX_PAUSE BIT(2)

/* link configuration for 1G port */
struct al_eth_link_config {
	int old_link;
	/* Describes what we actually have. */
	int	active_duplex;
	int	active_speed;

	/* current flow control status */
	uint8_t flow_ctrl_active;
	/* supported configuration (can be changed from ethtool) */
	uint8_t flow_ctrl_supported;

	/* the following are not relevant to RGMII */
	bool	force_1000_base_x;
	bool	autoneg;
};

/* SFP detection event */
enum al_eth_sfp_detect_evt {
	/* No change (no connect, disconnect, or new SFP module */
	AL_ETH_SFP_DETECT_EVT_NO_CHANGE,
	/* SFP module connected */
	AL_ETH_SFP_DETECT_EVT_CONNECTED,
	/* SFP module disconnected */
	AL_ETH_SFP_DETECT_EVT_DISCONNECTED,
	/* SFP module replaced */
	AL_ETH_SFP_DETECT_EVT_CHANGED,
};

/* SFP detection status */
struct al_eth_sfp_detect_stat {
	/* Status is valid (i.e. rest of fields are valid) */
	bool			valid;
	bool			connected;
	uint8_t			sfp_10g;
	uint8_t			sfp_1g;
	uint8_t			sfp_cable_tech;

	bool			lt_en;
	bool			an_en;
	enum al_eth_mac_mode	mac_mode;
};

/* Retimer parameters */
struct al_eth_retimer_params {
	al_bool				exist;
	enum al_eth_retimer_type	type;
	uint8_t				bus_id;
	uint8_t				i2c_addr;
	enum al_eth_retimer_channel	channel;
	enum al_eth_retimer_channel	tx_channel;
};

struct al_eth_stats_dev {
	u64 tx_timeout;
	u64 interface_up;
	u64 interface_down;
	/*
	 * UDMA secondary-IOFIC causes, split by severity (#175). The _errors
	 * are parity/AXI faults that risk data corruption and trigger a reset;
	 * the _hints (no-desc, prefetch promotion, header-split) are normal
	 * back-pressure indications and only count.
	 */
	u64 udma_m2s_errors;
	u64 udma_s2m_errors;
	u64 udma_hints;
	u64 udma_resets;
	/*
	 * Clause 49 BASE-R PCS counters, accumulated from the phylink poll.
	 * The hardware fields are clear-on-read and saturate (255 / 63), so
	 * these are lower bounds under a heavy error rate. Unlike throughput
	 * they do not clip at line rate, which is what makes them usable as a
	 * SerDes equalisation metric (#196, #207).
	 */
	u64 pcs_errored_blocks;
	u64 pcs_ber_events;
	/*
	 * Ethernet-controller drop/error counters, refreshed from
	 * al_eth_ec_stats_get() on each ethtool -S. The silicon counts far
	 * more than we used to read: these say WHERE a packet was dropped,
	 * which is the first question in #184/#122 and was unanswerable.
	 */
	u64 ec_faf_in_rx_short;
	u64 ec_faf_in_rx_long;
	u64 ec_faf_out_rx_short;
	u64 ec_faf_out_rx_long;
	u64 ec_faf_out_drop;
	u64 ec_rxf_in_fifo_err;
	u64 ec_lbf_in_fifo_err;
	u64 ec_rxf_out_drop_1_pkt;
	u64 ec_rxf_out_drop_2_pkt;
	u64 ec_rfw_in_vlan_drop;
	u64 ec_rfw_in_parse_drop;
	u64 ec_rfw_in_mac_drop;
	u64 ec_rfw_in_mac_ndet_drop;
	u64 ec_rfw_in_ctrl_drop;
	u64 ec_rfw_in_prot_i_drop;
	/*
	 * Stage packet counts. Paired in/out per stage, so a mismatch localises
	 * a silent loss to one block even when no drop counter fires (#210).
	 */
	u64 ec_faf_in_rx_pkt;
	u64 ec_faf_out_rx_pkt;
	u64 ec_rxf_in_rx_pkt;
	u64 ec_lbf_in_rx_pkt;
	u64 ec_rxf_out_rx_1_pkt;
	u64 ec_rxf_out_rx_2_pkt;
	u64 ec_rpe_1_in_rx_pkt;
	u64 ec_rpe_1_out_rx_pkt;
	u64 ec_rpe_2_in_rx_pkt;
	u64 ec_rpe_2_out_rx_pkt;
	u64 ec_rpe_3_in_rx_pkt;
	u64 ec_rpe_3_out_rx_pkt;
	u64 ec_tpe_in_tx_pkt;
	u64 ec_tpe_out_tx_pkt;
	u64 ec_tpm_tx_pkt;
	u64 ec_tfw_in_tx_pkt;
	u64 ec_tfw_out_tx_pkt;
	u64 ec_rfw_in_rx_pkt;
	u64 ec_rfw_in_mc;
	u64 ec_rfw_in_bc;
	u64 ec_rfw_in_vlan_exist;
	u64 ec_rfw_in_vlan_nexist;
	u64 ec_eee_in;
	/*
	 * Per-UDMA EC counters for the one UDMA this port uses
	 * (adapter->udma_num). msw_drop_q_full is the RX-side "host could not
	 * keep up" counter #184 needs; the rest bracket the TX path.
	 */
	u64 ecu_rfw_out_rx_pkt;
	u64 ecu_rfw_out_drop;
	u64 ecu_msw_in_rx_pkt;
	u64 ecu_msw_drop_q_full;
	u64 ecu_msw_drop_sop;
	u64 ecu_msw_drop_eop;
	u64 ecu_msw_wr_eop;
	u64 ecu_msw_out_rx_pkt;
	u64 ecu_tso_no_tso_pkt;
	u64 ecu_tso_tso_pkt;
	u64 ecu_tso_seg_pkt;
	u64 ecu_tso_pad_pkt;
	u64 ecu_tpm_tx_spoof;
	u64 ecu_tmi_in_tx_pkt;
	u64 ecu_tmi_out_to_mac;
	u64 ecu_tmi_out_to_rx;
	/*
	 * KR FEC corrected/uncorrectable, rev 3 (10G advanced) only - the HAL
	 * refuses rev <= 2 and these stay 0. Read even with FEC off so turning
	 * it on cannot leave the counters forgotten (#210).
	 */
	u64 fec_corrected;
	u64 fec_uncorrectable;
	/*
	 * UDMA engine counters from al_udma_stats_get(), which was an empty
	 * stub until #235. udma_rx_drop_pkt is the UDMA's own discard count -
	 * distinct from the EC drops above, which happen a stage earlier.
	 */
	u64 udma_tx_pkts;
	u64 udma_tx_bytes;
	u64 udma_tx_prefed_desc;
	u64 udma_tx_comp_pkt;
	u64 udma_tx_comp_desc;
	u64 udma_tx_ack_pkts;
	u64 udma_rx_pkts;
	u64 udma_rx_bytes;
	u64 udma_rx_prefed_desc;
	u64 udma_rx_comp_pkt;
	u64 udma_rx_comp_desc;
	u64 udma_rx_ack_pkts;
	u64 udma_rx_drop_pkt;
};

/* board specific private data structure */
struct al_eth_adapter {
	/* OS defined structs */
	struct net_device *netdev;
	struct pci_dev *pdev;
	enum board_t	board_type;
	u16 dev_id;
	u8 rev_id;

	/* Some features need tri-state capability,
	 * thus the additional *_CAPABLE flags.
	 */
	u32 flags;
#define AL_ETH_FLAG_MSIX_CAPABLE		(u32)(1 << 1)
#define AL_ETH_FLAG_MSIX_ENABLED		(u32)(1 << 2)
#define AL_ETH_FLAG_IN_NETPOLL			(u32)(1 << 3)
#define AL_ETH_FLAG_MQ_CAPABLE			(u32)(1 << 4)
#define AL_ETH_FLAG_SRIOV_CAPABLE		(u32)(1 << 5)
#define AL_ETH_FLAG_SRIOV_ENABLED		(u32)(1 << 6)
#define AL_ETH_FLAG_RESET_REQUESTED		(u32)(1 << 7)
/* Set across al_eth_close()'s cancel_work_sync() so a reset_task spinning on
 * rtnl_trylock() can bail out instead of deadlocking against it (#171). */
#define AL_ETH_FLAG_CLOSE_ONGOING		(u32)(1 << 8)

	struct al_hal_eth_adapter hal_adapter;

	/*
	 * rx packets that shorter that this len will be copied to the skb
	 * header
	 */
	unsigned int small_copy_len;

	/* Maximum size for rx buffer */
	unsigned int max_rx_buff_alloc_size;

	/* Tx fast path data */
	int num_tx_queues;

	/* Rx fast path data */
	int num_rx_queues;

	/* TX */
	struct al_eth_ring tx_ring[AL_ETH_NUM_QUEUES] ____cacheline_aligned_in_smp;

	/* RX */
	struct al_eth_ring rx_ring[AL_ETH_NUM_QUEUES];

#define AL_ETH_RXQ_NAPI_IDX(adapter, q)	(q)
#define AL_ETH_TXQ_NAPI_IDX(adapter, q)	((adapter)->num_rx_queues + (q))
	struct al_eth_napi al_napi[2 * AL_ETH_NUM_QUEUES];

	enum al_iofic_mode int_mode;
	unsigned int adaptive_intr_rate;

#define AL_ETH_MGMT_IRQ_IDX		0
#define AL_ETH_RXQ_IRQ_IDX(adapter, q)	(1 + (q))
#define AL_ETH_TXQ_IRQ_IDX(adapter, q)	(1 + (adapter)->num_rx_queues + (q))
	struct al_eth_irq irq_tbl[AL_ETH_MAX_MSIX_VEC];
	struct msix_entry *msix_entries;
	int	msix_vecs;
	int	irq_vecs;
	struct al_eth_intr_moderation_entry intr_moderation_table[AL_ETH_INTR_MAX_NUM_OF_LEVELS];
	unsigned int tx_usecs, rx_usecs; /* interrupt coalescing */

	unsigned int tx_ring_count;
	unsigned int tx_descs_count;
	unsigned int rx_ring_count;
	unsigned int rx_descs_count;

	/* RSS*/
	uint32_t toeplitz_hash_key[AL_ETH_RX_HASH_KEY_NUM];
#define AL_ETH_RX_RSS_TABLE_SIZE	AL_ETH_RX_THASH_TABLE_SIZE
	uint8_t	 rss_ind_tbl[AL_ETH_RX_RSS_TABLE_SIZE];

	uint32_t msg_enable;
	struct al_eth_mac_stats mac_stats;

	enum al_eth_mac_mode	mac_mode;
	bool			mac_mode_set; /* Relevant only when 'auto_speed' is set */
	u8 mac_addr[ETH_ALEN];
	/* mdio and phy*/
	bool			phy_exist;
	struct mii_bus		*mdio_bus;
	struct phy_device	*phydev;
	uint8_t			phy_addr;
	struct al_eth_link_config	link_config;

	/* HAL layer data */
	int	id_number;
	char	name[AL_ETH_NAME_MAX_LEN];
	void __iomem	*internal_pcie_base; /* use for ALPINE_NIC devices */
	void __iomem	*udma_base;
	void __iomem	*ec_base;
	void __iomem	*mac_base;
	void __iomem	*serdes_base;

	unsigned int	udma_num;

	struct al_eth_flow_control_params flow_ctrl_params;

	struct al_eth_adapter_params eth_hal_params;

	struct delayed_work	link_status_task;
	uint32_t		link_poll_interval; /* task interval in mSec */

	bool			serdes_init;
	struct phy		*serdes_phy; /* #409: generic PHY from DT phys= */
	struct al_serdes_grp_obj	*serdes_obj;
	uint8_t			serdes_grp;
	uint8_t			serdes_lane;

	bool			an_en;	/* run kr auto-negotiation */
	bool			lt_en;	/* run kr link-training */

	al_bool		sfp_detection_needed; /**< true if need to run sfp detection */
	bool		auto_speed; /**< true if allowed to change SerDes speed configuration */
	uint8_t		i2c_adapter_id; /**< identifier for the i2c adapter to use to access SFP+ module */
	enum al_eth_ref_clk_freq	ref_clk_freq; /**< reference clock frequency */
	unsigned int	mdio_freq; /**< MDIO frequency [Khz] */
	enum al_eth_board_ext_phy_if	phy_if;

	bool up;

	bool				last_link;
	bool				last_establish_failed;
	struct al_eth_lm_context	lm_context;
	bool				use_lm;

	/* 10G SFP+ port only (eth2): mainline phylink + sfp.c, set up in
	 * al_eth_probe() when use_lm && sfp_detection_needed && max_speed ==
	 * 10G. NULL for eth1 (RGMII, phy_exist=true, phylib) and any port
	 * that would have gone through the now-retired vendor group-LM.
	 * docs: debris/code/al_eth-phylink-wip/eth-10g-phylink.md */
	struct al_eth_phylink		*plink;
	struct device_node		*dt_node;

	bool				dont_override_serdes; /**< avoid overriding serdes parameters
								   to preset static values */
	spinlock_t			serdes_config_lock;

	uint32_t wol;

	struct al_eth_retimer_params	retimer;

	struct u64_stats_sync syncp;
	struct al_eth_stats_dev dev_stats;

	bool				phy_fixup_needed;

	enum al_eth_lm_max_speed	max_speed;
	bool				speed_detection;
	al_bool				auto_fec_enable;
	unsigned int			gpio_spd_1g_10g;
	unsigned int			gpio_spd_25g;
	unsigned int			gpio_sfp_present;
	al_bool				kr_fec_enable;

	struct 	work_struct 		reset_task;

	/* Re-kicks an RX ring that ran out of buffers (#305). */
	struct timer_list		rx_watchdog;

	/* MAC cross-check reporting (#222), out of band - never used by probe. */
	struct devlink			*devlink;
	struct devlink_health_reporter	*mac_hr;

	/* Board params provenance + debugfs dump (#221). */
	const char			*bp_origin;
	struct dentry			*bp_dbg;
};

/* SFP+ port (Linux eth1). Stock's "mac: [<base>] + [2]" is a COUNT of the MACs
 * allocated (ports 1 and 2), not an offset: port 1 takes base+0, so the 10G
 * port is base+1. Verified on hardware - stock gives ...a8:12, base ...a8:11. */
#define AL_ETH_10G_PORT_ID	2
#define AL_ETH_10G_MAC_OFFSET	1

/* One port's MAC cross-check: what the bootloader programmed vs what NOR says.
 * Any source may be absent - have_ec/have_nor say which, #222. */
struct al_eth_mac_check {
	unsigned int	port_id;
	u8		ec[ETH_ALEN];		/* EC forwarding table */
	u8		dt[ETH_ALEN];		/* DT local-mac-address */
	u8		nor[ETH_ALEN];		/* expected, per NOR */
	u8		nor_base[ETH_ALEN];	/* NOR base, before derivation */
	const char	*ec_src;
	const char	*dt_src;
	const char	*nor_src;
	int		nor_rc;
	bool		have_ec;
	bool		have_dt;
	bool		have_nor;
	bool		derived;		/* nor = base + AL_ETH_10G_MAC_OFFSET */
	bool		ec_match;		/* EC == NOR */
	bool		dt_match;		/* DT == NOR */
	bool		match;			/* every present source == NOR */
};

/* Never reports DT-vs-DT: NOR is the reference (#344). */
static inline const char *al_eth_mac_verdict(const struct al_eth_mac_check *c)
{
	if (!c->have_ec || !c->have_nor)
		return "unknown";
	if (c->have_dt && !c->dt_match)
		return c->ec_match ? "DT MISMATCH" : "MISMATCH";
	return c->ec_match ? "match" : "EC MISMATCH";
}

/* defined in al_eth_main.c, used by al_eth_sysfs.c */
struct al_udma *al_eth_udma_get(struct al_eth_adapter *adapter, int tx);
void al_eth_initial_moderation_table_restore_default(void);
void al_eth_init_intr_moderation_entry(enum al_eth_intr_moderation_level level,
		struct al_eth_intr_moderation_entry *entry);
void al_eth_get_intr_moderation_entry(enum al_eth_intr_moderation_level level,
	struct al_eth_intr_moderation_entry *entry);

/* defined in al_eth_main.c, used by al_eth_phylink.c */
void al_eth_link_leds_set(struct al_eth_adapter *adapter, int speed);

/* MAC cross-check (#222). al_eth_mac_verify() is in al_eth_main.c; the devlink
 * reporter wrapping it is in al_eth_devlink.c. Both are out-of-band only. */
int al_eth_mac_verify(struct al_eth_adapter *adapter,
		      struct al_eth_mac_check *out);
int al_eth_devlink_init(struct al_eth_adapter *adapter);
void al_eth_devlink_fini(struct al_eth_adapter *adapter);

/* Board params (#221), al_eth_boardparams.c. Load = read regs, validate,
 * else seed regs from DT. al_eth_mac_of_node() is in al_eth_main.c. */
struct al_eth_board_params;
struct device_node *al_eth_mac_of_node(struct pci_dev *pdev);
int al_eth_board_params_load(struct al_eth_adapter *adapter,
			     struct al_eth_board_params *p);
void al_eth_bp_debugfs_init(struct al_eth_adapter *adapter);
void al_eth_bp_debugfs_fini(struct al_eth_adapter *adapter);

#endif /* !(AL_ETH_H) */
