/*
 * The radio's bus for ath12k, where its pci.c and mhi.c would be: the K90's WCN7850 on PCIe root
 * complex 0. The kernel has powered the root complex and the card, trained the link and given BAR0
 * an address (bsd/dev/mhi_pcie.c, pcie=10); from there this does what ath12k's probe does for this
 * chip, in its order:
 *
 *   - probe: the chip's hardware version, ath12k's tables for it (wifi7/hw.c), the copy engines'
 *     and the data path's rings described, then core.c's start;
 *   - power up: the kernel's steps 7 and 8 (lx_os_rproc_boot()), the firmware through MHI to mission
 *     mode and QRTR on the IPCR channels, over which qmi.c then talks to the firmware;
 *   - registers: BAR0, with the window that ath12k's pci.c moves for offsets past 512 KiB;
 *   - interrupts: none. A thread looks at the copy engines every millisecond, and at the data path's
 *     ring groups once the driver has enabled them.
 *
 * The rest -- what to do with the radio once it is registered: scan, join, carry frames -- is the
 * station of src/lx_80211.c.
 */
#define LX_QMI_AS_IT_IS				/* (this file is where the driver's requests go past) */
#include <linux/kernel.h>
#include <linux/device.h>
#include <linux/io.h>
#include <linux/of.h>
#include <linux/of_reserved_mem.h>
#include <linux/skbuff.h>

#include "core.h"
#include "ce.h"
#include "debug.h"
#include "dp.h"
#include "dp_peer.h"
#include "hal.h"
#include "hif.h"
#include "pci.h"
#include "qmi.h"
#include "wifi7/core.h"
#include "wifi7/hal_desc.h"
#include "wifi7/hw.h"

#include <lx_os.h>
#include "lx.h"

#define TCSR_SOC_HW_VERSION	0x1b00000
#define WCN7850_WINDOW_REG	0x310c		/* wifi7/pci.c: WINDOW_REG_ADDRESS */
#define WINDOW_ENABLE_BIT	0x40000000	/* the window register (pci.c) */
#define WINDOW_VALUE_MASK	GENMASK(24, 19)
#define WINDOW_START		0x80000
#define WINDOW_RANGE_MASK	GENMASK(18, 0)
#define WCN7850_VENDOR		0x17cb
#define WCN7850_DEVICE		0x1107
#define DATA_BUDGET		64

static struct {
	u8 __iomem *mem;			/* BAR0 */
	u32 window;				/* what the window register was last set to; ~0: not known */
	spinlock_t window_lock;
	unsigned reads, writes;
	volatile bool looking;			/* the thread that looks at the rings is wanted ... */
	volatile bool looks;			/* ... and runs */
	volatile bool data;			/* ... and looks at the data path's groups as well */
	volatile bool in_pass;			/* ... and is in the middle of a look */
	volatile bool wake_pending;		/* wake requested while in pass or before sleep */
} bus;

/* ---- what the driver says (debug.c is not built) ------------------------------------------------- */

static void
driver_says(const char *kind, const char *format, va_list list, bool always)
{
	char line[320];
	size_t length;

	unsigned long long ms = lx_os_nanoseconds() / 1000000ull;

	vsnprintf(line, sizeof(line), format, list);
	length = strlen(line);
	/* (at the kernel's uptime, as the kernel's MHI lines have it; Linux ends a line for whoever has not) */
	if (always) {
		lx_tell("ath12k%s at %llu ms: %s%s", kind, ms, line, length != 0 && line[length - 1] == '\n' ? "" : "\n");
	} else {
		printf("ath12k%s at %llu ms: %s%s", kind, ms, line, length != 0 && line[length - 1] == '\n' ? "" : "\n");
	}
}

void
ath12k_info(struct ath12k_base *ab, const char *format, ...)
{
	va_list list;

	va_start(list, format);
	driver_says("", format, list, false);
	va_end(list);
}

void
ath12k_err(struct ath12k_base *ab, const char *format, ...)
{
	va_list list;

	va_start(list, format);
	driver_says(" ERROR", format, list, true);
	va_end(list);
}

void
__ath12k_warn(struct device *dev, const char *format, ...)
{
	va_list list;

	va_start(list, format);
	driver_says(" WARNS", format, list, true);
	va_end(list);
}

void
__ath12k_dbg(struct ath12k_base *ab, enum ath12k_debug_mask mask, const char *format, ...)
{
	va_list list;

	if (!(ath12k_debug_mask & mask)) {
		return;
	}
	va_start(list, format);
	driver_says(" (debug)", format, list, false);
	va_end(list);
}

void
ath12k_dbg_dump(struct ath12k_base *ab, enum ath12k_debug_mask mask, const char *msg, const char *prefix, const void *buf,
    size_t len)
{
}

/* ---- the chip's registers ---------------------------------------------------------------------- */

/*
 * As pci.c reaches them for a chip without static windows: the first 512 KiB of BAR0 are the chip's
 * first 512 KiB; the second show a 512 KiB window anywhere in the chip, chosen by bits 19..24 of the
 * offset written to the window register. MHI's registers, which the chip also has in a window of
 * its own (PCI_MHIREGLEN_REG..PCI_MHI_REGION_END), are reached at their place in the first 512 KiB.
 */
static u8 __iomem *
reach(u32 offset)
{
	u32 window;

	if (offset < WINDOW_START) {
		return (bus.mem + offset);
	}
	if (offset >= PCI_MHIREGLEN_REG && offset <= PCI_MHI_REGION_END) {
		return (bus.mem + ((offset - PCI_MHIREGLEN_REG) & WINDOW_RANGE_MASK));
	}
	window = u32_get_bits(offset, WINDOW_VALUE_MASK);
	if (window != bus.window) {
		iowrite32(WINDOW_ENABLE_BIT | window, bus.mem + WCN7850_WINDOW_REG);
		(void)ioread32(bus.mem + WCN7850_WINDOW_REG);
		bus.window = window;
	}
	return (bus.mem + WINDOW_START + (offset & WINDOW_RANGE_MASK));
}

static u32
bus_read32(struct ath12k_base *ab, u32 offset)
{
	u32 value;

	spin_lock_bh(&bus.window_lock);
	value = ioread32(reach(offset));
	spin_unlock_bh(&bus.window_lock);
	bus.reads++;
	return (value);
}

static void
bus_write32(struct ath12k_base *ab, u32 offset, u32 value)
{
	spin_lock_bh(&bus.window_lock);
	__asm __volatile("dsb sy");		/* (what was written to a ring is in memory before the chip is told of it) */
	iowrite32(value, reach(offset));
	spin_unlock_bh(&bus.window_lock);
	bus.writes++;
}

/* ---- in place of the interrupts ---------------------------------------------------------------- */

/*
 * Each copy engine is looked at as its interrupt would have ath12k do (ce.c:
 * ath12k_ce_per_engine_service(): what has been received goes to its owner, what has been sent is
 * given back), and once the driver has enabled the data path's "interrupts" so is each of the ring
 * groups (dp.h: ath12k_dp_service_srng(), what pci.c's NAPI poll calls). Once a millisecond while
 * nothing comes; again at once while a group has used up what it was allowed in one go.
 */
/*
 * The WMI endpoint's receive callback, wrapped once the endpoint is there: some events are said in hex before
 * ath12k gets them. Those of the STATS group, which ath12k does not handle (0x16005, which the firmware sends
 * right after WMI_INIT); the answer to ath12k's hardware mode request and the firmware's own change of mode
 * (seen at the first vdev start at 5 GHz), neither of which ath12k reads: old and new mode, and which MAC each
 * vdev is on; and each vdev start response, which names the MAC the vdev was started on. ath12k_wmi_op_rx() is
 * static; its address comes from the endpoint.
 */
static void (*wmi_rx)(struct ath12k_base *, struct sk_buff *);

static void
wmi_rx_said(struct ath12k_base *ab, struct sk_buff *skb)
{
	u32 id = skb->len >= sizeof(struct wmi_cmd_hdr) ?
	    le32_get_bits(((struct wmi_cmd_hdr *)skb->data)->cmd_id, WMI_CMD_HDR_CMD_ID) : 0;

	if ((id >> 12) == WMI_GRP_STATS || id == WMI_PDEV_SET_HW_MODE_RESP_EVENTID || id == WMI_PDEV_HW_MODE_TRANSITION_EVENTID ||
	    id == WMI_VDEV_START_RESP_EVENTID) {
		printf("lx: WMI event %#x, %u bytes:\n", id, skb->len);
		for (unsigned at = 0; at < skb->len && at < 1024; at += 32) {
			char line[3 * 32 + 1];
			unsigned n = 0;

			for (unsigned i = at; i < skb->len && i < at + 32; i++) {
				n += snprintf(line + n, sizeof(line) - n, " %02x", skb->data[i]);
			}
			printf("lx:   %04x%s\n", at, line);
		}
	}
	wmi_rx(ab, skb);
}

static void
wmi_rx_wrap(struct ath12k_base *ab)
{
	struct ath12k_htc_ep *ep;

	if (wmi_rx != NULL || ab->wmi_ab.wmi_endpoint_id[0] == ATH12K_HTC_EP_0 ||
	    ab->wmi_ab.wmi_endpoint_id[0] >= ATH12K_HTC_EP_COUNT) {
		return;
	}
	ep = &ab->htc.endpoint[ab->wmi_ab.wmi_endpoint_id[0]];
	if (ep->ep_ops.ep_rx_complete != NULL && ep->ep_ops.ep_rx_complete != wmi_rx_said) {
		wmi_rx = ep->ep_ops.ep_rx_complete;
		ep->ep_ops.ep_rx_complete = wmi_rx_said;
	}
}

/*
 * What becomes of the frames given to the data path, as the chip has them, read before ath12k takes the
 * completions: each descriptor put on a TCL ring, with how far the chip has read that ring and the peers the
 * firmware has mapped (the descriptor names its peer by AST index and hash); and each completion, with the block
 * that gave the frame back (TQM, or the firmware), its reason (enum hal_wbm_tqm_rel_reason, or for the firmware
 * enum hal_wbm_htt_tx_comp_status), how many times it was sent, and for which peer and traffic class. It is for
 * the first join after a start, whose message 2 of the handshake can stay queued until the vdev is stopped: this
 * says where it waits. The first TX_SAID_MOST lines only.
 */
#define TX_SAID_MOST	64

static struct {
	u32 queued[DP_TCL_NUM_RING_MAX];	/* each TCL ring's head as last looked at, in words */
	u32 done[DP_TCL_NUM_RING_MAX];		/* each completion ring's, likewise */
	unsigned said;
} watch;

static void
say_peers(struct ath12k_dp *dp)
{
	struct ath12k_dp_link_peer *peer;
	char line[240] = "";

	spin_lock_bh(&dp->dp_lock);
	list_for_each_entry(peer, &dp->peers, list) {
		snprintf(line + strlen(line), sizeof(line) - strlen(line), " %d (AST index %u, hash %u, vdev %d%s)", peer->peer_id,
		    peer->hw_peer_id, peer->ast_hash, peer->vdev_id, peer->sta != NULL ? ", a station" : "");
	}
	spin_unlock_bh(&dp->dp_lock);
	printf("lx:   the peers mapped:%s\n", line[0] != 0 ? line : " none");
	watch.said++;
}

static void
tx_watch(struct ath12k_base *ab)
{
	struct ath12k_dp *dp = ath12k_ab_to_dp(ab);
	unsigned long long ms = lx_os_nanoseconds() / 1000000ull;

	for (unsigned i = 0; i < dp->hw_params->max_tx_ring && i < DP_TCL_NUM_RING_MAX; i++) {
		struct hal_srng *tcl = &dp->hal->srng_list[dp->tx_ring[i].tcl_data_ring.ring_id];
		struct hal_srng *done = &dp->hal->srng_list[dp->tx_ring[i].tcl_comp_ring.ring_id];
		bool queued = false;
		u32 head, at;

		if (!tcl->initialized || !done->initialized) {
			continue;
		}
		for (;;) {
			struct hal_tcl_data_cmd d;
			u32 read;

			spin_lock_bh(&tcl->lock);
			head = tcl->u.src_ring.hp;
			read = READ_ONCE(*tcl->u.src_ring.tp_addr);
			if ((at = watch.queued[i]) != head) {
				memcpy(&d, tcl->ring_base_vaddr + at, sizeof(d));
				watch.queued[i] = (at + tcl->entry_size) % tcl->ring_size;
			}
			spin_unlock_bh(&tcl->lock);
			if (at == head || watch.said >= TX_SAID_MOST) {
				break;
			}
			printf("lx: tx at %llu ms: ring %u, entry %u queued (the chip has read to %u): bank %u, metadata %#x, %u bytes%s%s, "
			    "vdev %u, pmac %u, tid %u, AST index %u, hash %u\n", ms, i, at / tcl->entry_size, read / tcl->entry_size,
			    (unsigned)le32_get_bits(d.info0, HAL_TCL_DATA_CMD_INFO0_BANK_ID),
			    (unsigned)le32_get_bits(d.info1, HAL_TCL_DATA_CMD_INFO1_CMD_NUM),
			    (unsigned)le32_get_bits(d.info2, HAL_TCL_DATA_CMD_INFO2_DATA_LEN),
			    le32_get_bits(d.info0, HAL_TCL_DATA_CMD_INFO0_DESC_TYPE) ? " behind an extension descriptor" : "",
			    le32_get_bits(d.info2, HAL_TCL_DATA_CMD_INFO2_TO_FW) ? ", to the firmware" : "",
			    (unsigned)le32_get_bits(d.info3, HAL_TCL_DATA_CMD_INFO3_VDEV_ID),
			    (unsigned)le32_get_bits(d.info3, HAL_TCL_DATA_CMD_INFO3_PMAC_ID),
			    (unsigned)le32_get_bits(d.info3, HAL_TCL_DATA_CMD_INFO3_TID),
			    (unsigned)le32_get_bits(d.info4, HAL_TCL_DATA_CMD_INFO4_SEARCH_INDEX),
			    (unsigned)le32_get_bits(d.info4, HAL_TCL_DATA_CMD_INFO4_CACHE_SET_NUM));
			watch.said++;
			queued = true;
		}
		if (queued && watch.said < TX_SAID_MOST) {
			say_peers(dp);
		}

		/* (the chip writes a completion before it moves the head; ath12k takes them later in this same pass) */
		head = READ_ONCE(*done->u.dst_ring.hp_addr);
		dma_rmb();
		for (at = watch.done[i]; at != head && watch.said < TX_SAID_MOST; at = (at + done->entry_size) % done->ring_size) {
			const struct hal_wbm_completion_ring_tx *c = (const void *)(done->ring_base_vaddr + at);
			u32 source = le32_get_bits(c->info0, HAL_WBM_COMPL_TX_INFO0_REL_SRC_MODULE);

			printf("lx: tx at %llu ms: ring %u, a completion: given back by %s, reason %u, sent %u times, peer %u, tid %u "
			    "(the chip has read the ring to %u of %u)\n", ms, i, source == HAL_WBM_REL_SRC_MODULE_TQM ? "TQM" :
			    source == HAL_WBM_REL_SRC_MODULE_FW ? "the firmware" : "another block",
			    (unsigned)le32_get_bits(c->info0, HAL_WBM_COMPL_TX_INFO0_TQM_RELEASE_REASON),
			    (unsigned)le32_get_bits(c->info1, HAL_WBM_COMPL_TX_INFO1_TRANSMIT_COUNT),
			    (unsigned)le32_get_bits(c->info3, HAL_WBM_COMPL_TX_INFO3_PEER_ID),
			    (unsigned)le32_get_bits(c->info3, HAL_WBM_COMPL_TX_INFO3_TID),
			    READ_ONCE(*tcl->u.src_ring.tp_addr) / tcl->entry_size, tcl->u.src_ring.hp / tcl->entry_size);
			watch.said++;
		}
		watch.done[i] = head;
	}
}

static spinlock_t ce_locks[16];
static spinlock_t srng_locks[ATH12K_EXT_IRQ_GRP_NUM_MAX];

void
lx_pci_wake_rings(void)
{
	lx_os_lock();
	bus.wake_pending = true;
	lx_os_wakeup(&bus.looks);
	lx_os_unlock();
}

static void
ce_irq_handler(__unused void *context)
{
	lx_pci_wake_rings();
}

static void
dp_irq_handler(__unused void *context)
{
	lx_pci_wake_rings();
}

/*
 * ath12k (reg.c: ath12k_regd_update()) lets a radio that also has 6 GHz reach as far into 5 GHz as the country's
 * 6 GHz rules go, not its 5 GHz rules. A country without 6 GHz (CN) so leaves the radio 2.4 GHz alone in the channel
 * list the firmware is given when the radio starts (ath12k_reg_update_chan_list()), and each scan of 5 GHz
 * channels fails to start (scan event "start failed", reason 4). The 5 GHz rules' end is put back each pass, after
 * ath12k has worked the range out again for a new country, long before the radio is next started.
 */
static void
freq_range_5ghz(struct ath12k_base *ab)
{
	static bool said;

	for (int i = 0; i < ab->num_radios && i < MAX_RADIOS; i++) {
		struct ath12k *ar = ab->pdevs[i].ar;
		u32 end;

		if (ar == NULL || !ar->supports_6ghz || ab->reg_freq_5ghz.end_freq == 0 || ar->freq_range.end_freq == 0) {
			continue;
		}
		end = MHZ_TO_KHZ(ab->reg_freq_5ghz.end_freq);
		if (ar->freq_range.end_freq < end) {
			if (!said) {
				said = true;
				printf("lx: the radio's range ends at %u MHz, its country's 5 GHz rules at %u: 5 GHz is put back\n",
				    ar->freq_range.end_freq / 1000, ab->reg_freq_5ghz.end_freq);
			}
			ar->freq_range.end_freq = end;
		}
	}
}

static void
bus_looks(void *argument)
{
	struct ath12k_base *ab = argument;
	unsigned long long said = lx_os_nanoseconds();
	unsigned active_loops = 0;
	bool no_11d = lx_os_option("wifi_11d") == 0;

	bus.looks = true;
	while (bus.looking) {
		bool more = false;
		bool had_traffic = false;

		if (lx_os_nanoseconds() - said > 300000000000ull) {	/* every five minutes: how the station and memory stand */
			said = lx_os_nanoseconds();
			lx_station_say();
			lx_memory_say();
		}
		bus.in_pass = true;
		wmi_rx_wrap(ab);
		/*
		 * No 11d scans: with the service, ath12k starts one with every scan of a station vdev that has just been
		 * made, and the scans of a station without a network each get a new vdev. The firmware runs the 11d scan
		 * first, every channel, about 5.6 s, so each of wifid's scans took about 7 s. The bit comes with the
		 * service ready events; it is taken away again on every pass, long before the first vdev.
		 */
		if (no_11d) {
			clear_bit(WMI_TLV_SERVICE_11D_OFFLOAD, ab->wmi_ab.svc_map);
		}
		freq_range_5ghz(ab);
		for (unsigned i = 0; i < ab->hw_params->ce_count && i < nitems(ce_locks); i++) {
			spin_lock_bh(&ce_locks[i]);
			ath12k_ce_per_engine_service(ab, i);
			spin_unlock_bh(&ce_locks[i]);
		}
		if (bus.data && watch.said < TX_SAID_MOST) {
			tx_watch(ab);
		}
		for (unsigned i = 0; bus.data && i < ATH12K_EXT_IRQ_GRP_NUM_MAX; i++) {
			spin_lock_bh(&srng_locks[i]);
			int serviced = ath12k_dp_service_srng(ath12k_ab_to_dp(ab), &ab->ext_irq_grp[i], DATA_BUDGET);
			if (serviced > 0) {
				had_traffic = true;
			}
			more |= (serviced >= DATA_BUDGET);
			spin_unlock_bh(&srng_locks[i]);
		}
		bus.in_pass = false;

		lx_os_lock();
		if (bus.wake_pending) {
			had_traffic = true;
		}
		if (had_traffic) {
			active_loops = 100;
		}

		if (!more) {
			if (!bus.wake_pending && bus.looking) {
				unsigned long long sleep_ns;
				if (bus.data) {
					if (active_loops > 0) {
						sleep_ns = 1000000ull; /* 1 ms */
						active_loops--;
					} else {
						sleep_ns = 5000000ull; /* 5 ms */
					}
				} else {
					sleep_ns = 20000000ull; /* 20 ms */
				}
				lx_os_sleep(&bus.looks, sleep_ns);
			}
			bus.wake_pending = false;
		}
		lx_os_unlock();
	}
	bus.looks = false;
}

/* the data path's groups are looked at no more; returns when the thread is not in the middle of a look */
static void
bus_data_off(void)
{
	bus.data = false;
	lx_pci_wake_rings();
	while (bus.looks && bus.in_pass) {
		lx_pause_ms(1);
	}
}

/* ... nor the copy engines */
static void
bus_quiet(void)
{
	bus.data = false;
	bus.looking = false;
	lx_pci_wake_rings();
	while (bus.looks) {
		lx_pause_ms(1);
	}
}

/*
 * Cold-boot calibration (wifi_cbc=1), which Android's cnss2 runs before every start of this chip (device tree
 * qcom,wlan-cbc-enabled) and ath12k never does. cnss2 asks for it right after FW_READY; the firmware refuses it
 * (error 90) once ath12k has sent its logging and copy engine configuration for the mode "mission". So before the
 * first of those (ath12k_qmi_firmware_start(): the WLAN INI request) goes out: the calibration report (the size of
 * the CALDB segment, type 4, which the firmware fills), the mode "calibration" and the CAL_DONE indication awaited
 * (Android: about 8.3 s), and the mode "off". The firmware takes no mission after that (the request times out):
 * cnss2 powers the chip down and up in between. So ath12k's first start is refused here, lx_start() has the kernel
 * reset the card and boot its firmware again (lx_os_rproc_reboot()), and ath12k, seeing its WLFW server go and come
 * back, goes through its exchange once more: the host capability now says cal_done, and the firmware memory (the
 * CALDB segment with the calibration in it) is the same, ath12k keeping a segment of the same type and size. The
 * messages are cnss2's (wlan_firmware_service_v01.h); ath12k registers for CAL_DONE but has no handler for it.
 */
#define WLFW_CAL_REPORT_REQ		0x0026
#define WLFW_CAL_REPORT_REQ_MAX_LEN	43
#define WLFW_CAL_DONE_IND		0x003e

struct cal_report_req {
	u32 meta_data_len;
	u32 meta_data[5];
	u8 download_size_valid;
	u64 download_size;
};

static const struct qmi_elem_info cal_report_req_ei[] = {
	{ .data_type = QMI_DATA_LEN, .elem_len = 1, .elem_size = sizeof(u8), .array_type = NO_ARRAY, .tlv_type = 0x01,
	  .offset = offsetof(struct cal_report_req, meta_data_len) },
	{ .data_type = QMI_SIGNED_4_BYTE_ENUM, .elem_len = 5, .elem_size = sizeof(u32), .array_type = VAR_LEN_ARRAY,
	  .tlv_type = 0x01, .offset = offsetof(struct cal_report_req, meta_data) },
	{ .data_type = QMI_OPT_FLAG, .elem_len = 1, .elem_size = sizeof(u8), .array_type = NO_ARRAY, .tlv_type = 0x12,
	  .offset = offsetof(struct cal_report_req, download_size_valid) },
	{ .data_type = QMI_UNSIGNED_8_BYTE, .elem_len = 1, .elem_size = sizeof(u64), .array_type = NO_ARRAY,
	  .tlv_type = 0x12, .offset = offsetof(struct cal_report_req, download_size) },
	{ .data_type = QMI_EOTI, .array_type = NO_ARRAY, .tlv_type = QMI_COMMON_TLV_TYPE },
};

struct cal_result {
	struct qmi_response_type_v01 resp;
};

/* qmi.c's qmi_wlanfw_wlan_mode_req_msg_v01_ei, which is static there */
static const struct qmi_elem_info cal_mode_req_ei[] = {
	{ .data_type = QMI_UNSIGNED_4_BYTE, .elem_len = 1, .elem_size = sizeof(u32), .array_type = NO_ARRAY, .tlv_type = 0x01,
	  .offset = offsetof(struct qmi_wlanfw_wlan_mode_req_msg_v01, mode) },
	{ .data_type = QMI_OPT_FLAG, .elem_len = 1, .elem_size = sizeof(u8), .array_type = NO_ARRAY, .tlv_type = 0x10,
	  .offset = offsetof(struct qmi_wlanfw_wlan_mode_req_msg_v01, hw_debug_valid) },
	{ .data_type = QMI_UNSIGNED_1_BYTE, .elem_len = 1, .elem_size = sizeof(u8), .array_type = NO_ARRAY, .tlv_type = 0x10,
	  .offset = offsetof(struct qmi_wlanfw_wlan_mode_req_msg_v01, hw_debug) },
	{ .data_type = QMI_EOTI, .array_type = NO_ARRAY, .tlv_type = QMI_COMMON_TLV_TYPE },
};

static const struct qmi_elem_info cal_result_ei[] = {
	{ .data_type = QMI_STRUCT, .elem_len = 1, .elem_size = sizeof(struct qmi_response_type_v01), .array_type = NO_ARRAY,
	  .tlv_type = 0x02, .offset = offsetof(struct cal_result, resp), .ei_array = qmi_response_type_v01_ei },
	{ .data_type = QMI_EOTI, .array_type = NO_ARRAY, .tlv_type = QMI_COMMON_TLV_TYPE },
};

static struct ath12k_base *probing;	/* the driver being started (probe()) */
static volatile int cbc_state;		/* 0, 1 calibrating, 2 calibrated: the card to be reset, 3 reset */

static int
cbc_send(struct qmi_handle *qmi, struct sockaddr_qrtr *sq, int msg_id, size_t largest, const struct qmi_elem_info *ei,
    const void *request, const char *what)
{
	struct cal_result result;
	struct qmi_txn txn;
	int ret;

	memset(&result, 0, sizeof(result));
	if ((ret = qmi_txn_init(qmi, &txn, cal_result_ei, &result)) < 0) {
		return (ret);
	}
	if ((ret = qmi_send_request(qmi, sq, &txn, msg_id, largest, ei, request)) < 0) {
		qmi_txn_cancel(&txn);
		return (ret);
	}
	ret = qmi_txn_wait(&txn, msecs_to_jiffies(5000));
	printf("lx: calibration: %s: %d, result %u, error %u\n", what, ret, result.resp.result, result.resp.error);
	return (ret < 0 ? ret : result.resp.result != QMI_RESULT_SUCCESS_V01 ? -EIO : 0);
}

static bool
calibrate(struct qmi_handle *qmi, struct sockaddr_qrtr *sq)
{
	struct ath12k_base *ab = probing;
	struct cal_report_req report;
	struct qmi_wlanfw_wlan_mode_req_msg_v01 mode;
	unsigned before = lx_os_qmi_unhandled(WLFW_CAL_DONE_IND), done;
	unsigned long long began;

	memset(&report, 0, sizeof(report));
	report.download_size_valid = 1;
	for (u32 i = 0; ab != NULL && i < ab->qmi.mem_seg_count && i < ATH12K_QMI_WLANFW_MAX_NUM_MEM_SEG_V01; i++) {
		if (ab->qmi.target_mem[i].type == CALDB_MEM_REGION_TYPE) {
			report.download_size = ab->qmi.target_mem[i].size;
		}
	}
	printf("lx: calibration (wifi_cbc=%u): the CALDB segment has %llu bytes\n", lx_os_option("wifi_cbc"),
	    (unsigned long long)report.download_size);
	if (cbc_send(qmi, sq, WLFW_CAL_REPORT_REQ, WLFW_CAL_REPORT_REQ_MAX_LEN, cal_report_req_ei, &report,
	    "the report") != 0) {
		return (false);
	}
	memset(&mode, 0, sizeof(mode));
	mode.mode = 7;
	mode.hw_debug_valid = 1;
	if (cbc_send(qmi, sq, QMI_WLANFW_WLAN_MODE_REQ_V01, QMI_WLANFW_WLAN_MODE_REQ_MSG_V01_MAX_LEN, cal_mode_req_ei, &mode,
	    "the mode \"calibration\"") != 0) {
		return (false);
	}
	began = lx_os_nanoseconds();
	while ((done = lx_os_qmi_unhandled(WLFW_CAL_DONE_IND)) == before && lx_os_nanoseconds() - began < 30000000000ull) {
		lx_pause_ms(20);
	}
	printf("lx: calibration: %s %llu ms after the mode was asked for\n", done != before ? "CAL_DONE" : "NO CAL_DONE",
	    (lx_os_nanoseconds() - began) / 1000000ull);
	if (done == before) {
		return (false);
	}
	mode.mode = 4;
	(void)cbc_send(qmi, sq, QMI_WLANFW_WLAN_MODE_REQ_V01, QMI_WLANFW_WLAN_MODE_REQ_MSG_V01_MAX_LEN, cal_mode_req_ei,
	    &mode, "the mode \"off\"");
	if (ab != NULL) {
		ab->qmi.cal_done = 1;
	}
	return (true);
}

/*
 * A request of the driver's to the firmware, on its way out (linux/soc/qcom/qmi.h, ours): the mode
 * asked for is said, it being the line between the exchange and the radio's use. With wifi_cbc the
 * first start of the firmware waits for the calibration above.
 */
int
lx_qmi_send_request(struct qmi_handle *qmi, struct sockaddr_qrtr *sq, struct qmi_txn *txn, int msg_id, size_t largest,
    const struct qmi_elem_info *ei, const void *structure)
{
	static bool calibrated;

	if (msg_id == ATH12K_QMI_WLANFW_WLAN_INI_REQ_V01 && lx_os_option("wifi_cbc") != 0 && !calibrated) {
		calibrated = true;
		cbc_state = 1;
		if (calibrate(qmi, sq)) {
			if (lx_os_option("wifi_cbc") == 3) {
				/* a test: no reset; after "off", ath12k's own start goes on (INI, configuration, mission) */
				cbc_state = 0;
				printf("lx: calibration: done; wifi_cbc=3: the mission is asked for without a reset\n");
			} else {
				cbc_state = 2;	/* (lx_start() resets the card; this start of ath12k's ends here) */
				return (-ECANCELED);
			}
		} else {
			cbc_state = 0;
			printf("lx: calibration: not done; the mission goes ahead without it\n");
		}
	}
	if (msg_id == QMI_WLANFW_WLAN_MODE_REQ_V01) {
		u32 mode = ((const struct qmi_wlanfw_wlan_mode_req_msg_v01 *)structure)->mode;

		lx_tell("lx: the firmware is asked for mode %u (0: mission, 4: off, 7: calibration)\n", mode);
	}
	return (qmi_send_request(qmi, sq, txn, msg_id, largest, ei, structure));
}

/* ---- the bus's operations ------------------------------------------------------------------------ */

/* pci.c: ath12k_pci_start(), with the thread above where it enables the interrupts */
static int
bus_start(struct ath12k_base *ab)
{
	printf("lx: the driver starts the bus: buffers for the copy engines that receive (%u reads and %u writes of the chip's "
	    "registers so far)\n", bus.reads, bus.writes);
	for (unsigned i = 0; i < nitems(ce_locks); i++) {
		spin_lock_init(&ce_locks[i]);
	}
	for (unsigned i = 0; i < ATH12K_EXT_IRQ_GRP_NUM_MAX; i++) {
		spin_lock_init(&srng_locks[i]);
	}
	ath12k_ce_rx_post_buf(ab);
	bus.wake_pending = false;
	bus.looking = true;
	if (lx_os_thread("wifi-rings", bus_looks, ab) != 0) {
		bus.looking = false;
		return (-ENOMEM);
	}
	lx_tell("lx: the rings are set up and the copy engines have their buffers: the bus is started\n");
	return (0);
}

/* pci.c: ath12k_pci_stop() */
static void
bus_stop(struct ath12k_base *ab)
{
	bus_quiet();
	ath12k_ce_cleanup_pipes(ab);
	printf("lx: the driver stops the bus (%u reads and %u writes of the chip's registers in all)\n", bus.reads, bus.writes);
}

/* pci.c: ath12k_pci_map_service_to_pipe(): which copy engines carry a service, by the chip's table */
static int
bus_map_service_to_pipe(struct ath12k_base *ab, u16 service, u8 *up, u8 *down)
{
	bool has_up = false, has_down = false;

	for (u32 i = 0; i < ab->hw_params->svc_to_ce_map_len; i++) {
		const struct service_to_pipe *entry = &ab->hw_params->svc_to_ce_map[i];
		u32 direction = __le32_to_cpu(entry->pipedir);

		if (__le32_to_cpu(entry->service_id) != service) {
			continue;
		}
		if (direction == PIPEDIR_IN || direction == PIPEDIR_INOUT) {
			*down = (u8)__le32_to_cpu(entry->pipenum);
			has_down = true;
		}
		if (direction == PIPEDIR_OUT || direction == PIPEDIR_INOUT) {
			*up = (u8)__le32_to_cpu(entry->pipenum);
			has_up = true;
		}
	}
	return (has_up && has_down ? 0 : -ENOENT);
}

/* pci.c: ath12k_pci_power_up(): the card's reset and the firmware's download are the kernel's (steps 7 and 8) */
static int
bus_power_up(struct ath12k_base *ab)
{
	int error = lx_os_rproc_boot();

	spin_lock_bh(&bus.window_lock);
	bus.window = ~0u;			/* (the kernel's steps moved it) */
	spin_unlock_bh(&bus.window_lock);
	return (-error);
}

static void
bus_power_down(struct ath12k_base *ab, bool is_suspend)
{
	lx_tell("lx: the driver powers the card down: it is left running (the kernel does not stop it yet)\n");
}

/* pci.c: ath12k_pci_ext_irq_enable(): the data path's rings are set up, and are looked at from here on */
static void
bus_irq_enable(struct ath12k_base *ab)
{
	for (unsigned i = 0; i < ATH12K_EXT_IRQ_GRP_NUM_MAX; i++) {
		ab->ext_irq_grp[i].ab = ab;
		ab->ext_irq_grp[i].grp_id = i;
	}
	set_bit(ATH12K_FLAG_EXT_IRQ_ENABLED, &ab->dev_flags);
	bus.data = true;
}

static void
bus_irq_disable(struct ath12k_base *ab)
{
	if (test_and_clear_bit(ATH12K_FLAG_EXT_IRQ_ENABLED, &ab->dev_flags)) {
		bus_data_off();
	}
}

/* (no interrupt vectors are offered: ce.c and dp.c then set the rings up without any) */
static const struct ath12k_hif_ops bus_ops = {
	.read32 = bus_read32,
	.write32 = bus_write32,
	.irq_enable = bus_irq_enable,
	.irq_disable = bus_irq_disable,
	.start = bus_start,
	.stop = bus_stop,
	.map_service_to_pipe = bus_map_service_to_pipe,
	.power_up = bus_power_up,
	.power_down = bus_power_down,
};

/* ---- what the driver asks of a Linux kernel and its device tree, of which there is none --------------- */

struct device_node *
of_parse_phandle(const struct device_node *np, const char *name, int index)
{
	return (NULL);
}

const struct property *
of_find_property(const struct device_node *np, const char *name, int *lenp)
{
	return (NULL);
}

int
of_property_read_string(const struct device_node *np, const char *name, const char **out)
{
	return (-EINVAL);
}

/* the machine's memory, which core.c weighs for the QCN9274 only: more than enough */
void
si_meminfo(struct sysinfo *info)
{
	memset(info, 0, sizeof(*info));
	info->mem_unit = PAGE_SIZE;
	info->totalram = (1ul << 30) / PAGE_SIZE;
}

/* ---- the entries ---------------------------------------------------------------------------------- */

static struct ath12k_base *volatile driver;	/* the driver, while it is up: between lx_start() and lx_stop() */

/* After the driver is registered: what the firmware said of the radio. */
static void
say_radio(struct ath12k_base *ab)
{
	const struct ath12k_wmi_target_cap_arg *t = &ab->target_caps;

	printf("lx: THE FIRMWARE SAYS OF THE RADIO: %u radio(s); %u chains (mask %#x); up to %u channels in a scan; phy %#x, "
	    "HT %#x, VHT %#x, system %#x; its address %02x:%02x:%02x:%02x:%02x:%02x\n", ab->num_radios, t->num_rf_chains,
	    t->txrx_chainmask, t->max_num_scan_channels, t->phy_capability, t->ht_cap_info, t->vht_cap_info, t->sys_cap_info,
	    ab->mac_addr[0], ab->mac_addr[1], ab->mac_addr[2], ab->mac_addr[3], ab->mac_addr[4], ab->mac_addr[5]);
}

/* pci.c: ath12k_pci_probe() and wifi7/pci.c: ath12k_wifi7_pci_probe(), for this chip */
static int
probe(struct ath12k_base **out)
{
	static struct device device;
	unsigned long long physical;
	unsigned long size;
	struct ath12k_base *ab;
	u32 version;
	int ret;

	if ((ret = lx_os_radio_registers(&physical, &size)) != 0) {
		lx_tell("lx: the kernel has no card on PCIe for the driver (%d): pcie=10 brings it up\n", ret);
		return (ret);
	}
	spin_lock_init(&bus.window_lock);
	bus.window = ~0u;
	bus.mem = lx_os_map_registers(physical, size);
	device.kobj.name = "wifi";
	ab = ath12k_core_alloc(&device, 0, ATH12K_BUS_PCI);
	if (bus.mem == NULL || ab == NULL) {
		return (ENOMEM);
	}
	ab->dev = &device;
	ab->mem = bus.mem;			/* (hal.c reckons the rings' register offsets from it) */
	ab->mem_len = size;
	ab->hif.ops = &bus_ops;
	ab->fw_mode = ATH12K_FIRMWARE_MODE_NORMAL;
	ab->id.vendor = WCN7850_VENDOR;
	ab->id.device = WCN7850_DEVICE;
	ab->id.bdf_search = ATH12K_BDF_SEARCH_BUS_AND_BOARD;
	ab->static_window_map = false;
	ab->target_mem_mode = ATH12K_QMI_MEMORY_MODE_DEFAULT;
	version = bus_read32(ab, TCSR_SOC_HW_VERSION);
	printf("lx: BAR0 at %#llx (%lu KiB); the chip's hardware version %#x\n", physical, size >> 10, version);
	if (u32_get_bits(version, GENMASK(11, 8)) != 2) {
		lx_tell("lx: the WCN7850's hardware version is %#x: ath12k knows 2.0 only\n", version);
		return (ENODEV);
	}
	ab->hw_rev = ATH12K_HW_WCN7850_HW20;
	if ((ret = ath12k_wifi7_hw_init(ab)) != 0 || (ret = ath12k_core_pre_init(ab)) != 0 ||
	    (ret = ath12k_hal_srng_init(ab)) != 0 || (ret = ath12k_ce_alloc_pipes(ab)) != 0) {
		lx_tell("lx: the driver does not get as far as its exchange with the firmware: %d\n", ret);
		return (-ret);
	}
	if (lx_os_option("wifi_hostcap") == 1) {
		/*
		 * The host capability as Android's cnss2 sends it on this phone: feature list 0x6 and no nm_modem
		 * (its device tree has no qcom,sleep-clk-support). ath12k sends 0x18 and nm_modem 0xe (internal
		 * sleep clock, host C-states, PCIe global reset), both from hw_params.
		 */
		static struct ath12k_hw_params cnss2;

		cnss2 = *ab->hw_params;
		cnss2.internal_sleep_clock = false;
		cnss2.qmi_cnss_feature_bitmap = BIT(1) | BIT(2);
		ab->hw_params = &cnss2;
		printf("lx: wifi_hostcap=1: feature list %#llx, no nm_modem\n",
		    (unsigned long long)cnss2.qmi_cnss_feature_bitmap);
	}
	if (lx_os_option("wifi_mlo") == 1) {
		/*
		 * Single-chip MLO, as cnss2 runs this chip, so that the host capability carries the MLO fields
		 * (max_mlo_peer 32, one chip, two links): WLAN.HMT.2.0-02977 sizes its location service's pools by
		 * max_mlo_peer and fails with fatal 386 when it is absent (bsd/dev/mhi_pcie_wlfw.c, pcie_mlo). ath12k
		 * takes the bit from the PHY capability, which this firmware reports as 0; the reply only ever sets it.
		 */
		ab->single_chip_mlo_support = true;
		printf("lx: wifi_mlo=1: single-chip MLO, max_mlo_peer %u\n", ab->hw_params->max_mlo_peer);
	}
	if (lx_os_option("wifi_11d") == 0) {
		/*
		 * The country is given, not looked for: ath12k sends ab->new_alpha2 when it registers the radio
		 * (mac.c: ath12k_mac_hw_register(), as it does after an 11d scan has found one). CN, which is also what
		 * the kernel tells iOS (bsd/dev/annibale/annibale_apple80211.c, COUNTRY_CODE). The 11d scans are off
		 * (bus_looks()). wifi_11d=1: the board file's country (US) until an 11d scan finds another.
		 */
		memcpy(ab->new_alpha2, "CN", 2);
		printf("lx: the radio's country is CN, without 11d scans (wifi_11d=1: as the board file says, then 11d)\n");
	}
	/* pci.c: ath12k_pci_init_qmi_ce_config() */
	ab->qmi.ce_cfg.tgt_ce = ab->hw_params->target_ce_config;
	ab->qmi.ce_cfg.tgt_ce_len = ab->hw_params->target_ce_count;
	ab->qmi.ce_cfg.svc_to_ce_map = ab->hw_params->svc_to_ce_map;
	ab->qmi.ce_cfg.svc_to_ce_map_len = ab->hw_params->svc_to_ce_map_len;
	ab->qmi.service_ins_id = ab->hw_params->qmi_service_ins_id;
	if ((ret = ath12k_wifi7_arch_init(ab)) != 0) {
		lx_tell("lx: the driver's data path cannot be set up: %d\n", ret);
		return (-ret);
	}
	printf("lx: the driver (\"%s\") is set up; its exchange with the firmware begins\n", ab->hw_params->name);
	probing = ab;
	*out = ab;
	return (0);
}

int
lx_start(void)
{
	struct ath12k_base *ab;
	unsigned long long began;
	bool up;
	int ret;

	if (lx_prepare() != 0) {
		lx_tell("lx: no thread, or no memory the radio can be given\n");
		return (ENOMEM);
	}
	ath12k_debug_mask = lx_os_option("wifi_quiet") ? 0 : ATH12K_DBG_QMI | ATH12K_DBG_BOOT | ATH12K_DBG_PCI |
	    ATH12K_DBG_WMI | ATH12K_DBG_REG | ATH12K_DBG_MAC;
	if ((ret = probe(&ab)) != 0) {
		return (ret);
	}
	if ((ret = ath12k_core_init(ab)) != 0) {
		lx_tell("lx: the driver's start fails: %d\n", ret);
		return (-ret);
	}

	/*
	 * The rest happens on the driver's own threads, until core.c has registered the radio (the flag
	 * below) or the exchange with the firmware has failed. It went well if the bus is still up.
	 */
	began = lx_os_nanoseconds();
	while (!test_bit(ATH12K_FLAG_REGISTERED, &ab->dev_flags) && (!test_bit(ATH12K_FLAG_QMI_FAIL, &ab->dev_flags) ||
	    cbc_state == 1 || cbc_state == 2) && lx_os_nanoseconds() - began < 60000000000ull) {
		if (cbc_state == 2) {
			/* calibrated: the card reset and its firmware booted again, for ath12k's second exchange */
			lx_pause_ms(500);
			cbc_state = 3;
			ret = lx_os_rproc_reboot();
			spin_lock_bh(&bus.window_lock);
			bus.window = ~0u;
			spin_unlock_bh(&bus.window_lock);
			clear_bit(ATH12K_FLAG_QMI_FAIL, &ab->dev_flags);
			lx_tell("lx: calibration: the card is reset and its firmware booted again: %d\n", ret);
			began = lx_os_nanoseconds();
		}
		lx_pause_ms(10);
	}
	up = test_bit(ATH12K_FLAG_REGISTERED, &ab->dev_flags) && bus.looks;
	lx_tell("lx: %llu ms after its start the driver %s; its flags: %#lx\n", (lx_os_nanoseconds() - began) / 1000000ull,
	    up ? "IS UP: the radio is registered" : test_bit(ATH12K_FLAG_REGISTERED, &ab->dev_flags) ?
	    "HAS GIVEN UP on the way and wound itself down" : "HAS NOT GOT THROUGH its exchange with the firmware", ab->dev_flags);
	if (!up) {
		return (test_bit(ATH12K_FLAG_REGISTERED, &ab->dev_flags) ? ETIMEDOUT : EIO);
	}
	lx_pause_ms(1000);			/* (for what the firmware says unasked once it is ready) */
	say_radio(ab);
	if (lx_os_option("wifi_hw_mode") != 0) {
		/*
		 * A test: core.c puts the chip in DBS (1) once WMI is ready; wifi_hw_mode=N+1 asks for mode N instead (0 single
		 * MAC, 5 DBS or SBS, as the firmware lists them), to see which MAC each band's channels end up on.
		 */
		unsigned mode = lx_os_option("wifi_hw_mode") - 1;

		ret = ath12k_wmi_set_hw_mode(ab, (enum wmi_host_hw_mode_config_type)mode);
		printf("lx: wifi_hw_mode: hardware mode %u asked for: %d\n", mode, ret);
	}

	driver = ab;
	if (lx_os_option("wifi_station")) {
		/* whoever wants a network asks the kernel, and the kernel asks the station: the driver stays up until lx_stop() */
		if ((ret = lx_station_offer()) == 0) {
			return (0);
		}
	} else if (lx_os_option("wifi_join")) {
		if ((ret = lx_station_join()) == 0) {
			return (0);		/* the network is joined, and the driver stays up until lx_stop() */
		}
	} else {
		ret = lx_os_option("wifi_scan") ? lx_station_scan() : 0;
		if (ret == 0) {
			return (0);		/* (the driver stays up, registered, for whoever looks next) */
		}
	}
	lx_stop();
	return (ret);
}

/* The thread that counts the ticks, and the memory the radio is shown: once. 0, or an errno. */
int
lx_prepare(void)
{
	return (lx_base_init() != 0 || lx_pool_init() != 0 ? ENOMEM : 0);
}

/* The network left, and the driver down as its own removal does it. */
void
lx_stop(void)
{
	struct ath12k_base *ab = driver;

	if (ab == NULL) {
		return;
	}
	driver = NULL;
	lx_station_withdraw();
	lx_station_leave();
	ath12k_core_deinit(ab);
	lx_tell("lx: the driver is down again\n");
}

int
lx_transmit(const unsigned char *frame, unsigned long length)
{
	return (driver != NULL ? lx_station_send(frame, length) : ENETDOWN);
}
