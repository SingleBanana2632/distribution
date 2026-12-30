/*
 * xdplus-bt-bridge.c - MT6630 /dev/stpbt <-> /dev/vhci H4 HCI bridge & smoke test
 *
 * AI-assisted provenance note: Written with AI assistance for Stage 1 mainline
 * Linux 6.12 bring-up on GPD XD+ (MT8176 + MT6630). Review before upstreaming.
 *
 * Modes:
 *   xdplus-bt-bridge            Run /dev/stpbt <-> /dev/vhci daemon (creates hci0)
 *   xdplus-bt-bridge --smoke    Run direct /dev/stpbt H4 HCI & 3s BLE scan smoke test
 *   xdplus-bt-bridge --hci-test Bring up hci0 via AF_BLUETOOTH and verify controller
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define STPBT_DEV "/dev/stpbt"
#define VHCI_DEV  "/dev/vhci"

#define H4_CMD    0x01
#define H4_ACL    0x02
#define H4_SCO    0x03
#define H4_EVT    0x04
#define H4_ISO    0x05
#define H4_VENDOR 0xff

#define RX_BUF_SIZE 8192
#define TX_BUF_SIZE 2048

/* Minimal Linux Bluetooth UAPI definitions (avoids libbluetooth-dev dependency) */
#ifndef AF_BLUETOOTH
#define AF_BLUETOOTH 31
#endif
#define BTPROTO_HCI 1
#define HCI_CHANNEL_RAW     0
#define HCI_CHANNEL_CONTROL 3
#define HCI_DEV_NONE        0xffff
#define HCI_DEV_UP  _IOW('H', 201, int)
#define HCI_DEV_GET _IOR('H', 211, int)

#define MGMT_OP_SET_POWERED     0x0005
#define MGMT_OP_SET_LE          0x000d
#define MGMT_OP_START_DISCOVERY 0x0023
#define MGMT_OP_STOP_DISCOVERY  0x0024
#define MGMT_EV_CMD_COMPLETE    0x0001
#define MGMT_EV_CMD_STATUS      0x0002
#define MGMT_EV_DEVICE_FOUND    0x0012

struct xd_mgmt_hdr {
	uint16_t opcode;
	uint16_t index;
	uint16_t len;
} __attribute__((packed));

struct xd_sockaddr_hci {
	sa_family_t    hci_family;
	unsigned short hci_dev;
	unsigned short hci_channel;
};

struct xd_hci_dev_stats {
	uint32_t err_rx;
	uint32_t err_tx;
	uint32_t cmd_tx;
	uint32_t evt_rx;
	uint32_t acl_tx;
	uint32_t acl_rx;
	uint32_t sco_tx;
	uint32_t sco_rx;
	uint32_t byte_rx;
	uint32_t byte_tx;
};

struct xd_hci_dev_info {
	uint16_t dev_id;
	char     name[8];
	uint8_t  bdaddr[6];
	uint32_t flags;
	uint8_t  type;
	uint8_t  features[8];
	uint32_t pkt_type;
	uint32_t link_policy;
	uint32_t link_mode;
	uint16_t acl_mtu;
	uint16_t acl_pkts;
	uint16_t sco_mtu;
	uint16_t sco_pkts;
	struct xd_hci_dev_stats stat;
};

struct xd_hci_filter {
	uint32_t type_mask;
	uint32_t event_mask[2];
	uint16_t opcode;
};

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig)
{
	(void)sig;
	g_stop = 1;
}

static uint64_t now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

static ssize_t write_all(int fd, const uint8_t *buf, size_t len)
{
	size_t off = 0;
	int retries = 0;

	while (off < len) {
		ssize_t n = write(fd, buf + off, len - off);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			if (errno == EAGAIN || errno == EWOULDBLOCK) {
				if (++retries > 200)
					return -1;
				struct pollfd pfd = { .fd = fd, .events = POLLOUT };
				poll(&pfd, 1, 10);
				continue;
			}
			return -1;
		}
		retries = 0;
		off += (size_t)n;
	}
	return (ssize_t)off;
}

/*
 * Determine full H4 packet length from buffer head.
 * Returns:
 *   >0  complete packet length expected
 *    0  need more bytes for header
 *   -1  invalid packet indicator byte
 */
static int h4_expected_len(const uint8_t *buf, size_t len, int allow_cmd)
{
	if (len == 0)
		return 0;

	switch (buf[0]) {
	case H4_CMD:
		if (!allow_cmd)
			return -1;
		if (len < 4)
			return 0;
		return 4 + (int)buf[3];
	case H4_EVT:
		if (len < 3)
			return 0;
		return 3 + (int)buf[2];
	case H4_ACL:
		if (len < 5)
			return 0;
		return 5 + (int)(buf[3] | ((uint16_t)buf[4] << 8));
	case H4_SCO:
		if (len < 4)
			return 0;
		return 4 + (int)buf[3];
	case H4_ISO:
		if (len < 5)
			return 0;
		return 5 + (int)((buf[3] | ((uint16_t)buf[4] << 8)) & 0x3fff);
	default:
		return -1;
	}
}

/* Send an HCI command on a raw H4 fd and wait for matching Command Complete */
static int h4_send_cmd_wait(int fd, const uint8_t *cmd, size_t cmd_len,
			    uint8_t *rx_buf, size_t *rx_used,
			    uint8_t *out_evt, size_t out_cap, size_t *out_len,
			    int timeout_ms)
{
	uint16_t opcode = (uint16_t)(cmd[1] | ((uint16_t)cmd[2] << 8));
	uint64_t deadline = now_ms() + (uint64_t)timeout_ms;

	if (write_all(fd, cmd, cmd_len) != (ssize_t)cmd_len) {
		fprintf(stderr, "write cmd 0x%04x failed: %s\n", opcode, strerror(errno));
		return -1;
	}

	while (now_ms() < deadline) {
		/* First drain any complete packets already in rx_buf */
		while (*rx_used > 0) {
			int elen = h4_expected_len(rx_buf, *rx_used, 0);
			if (elen < 0) {
				memmove(rx_buf, rx_buf + 1, *rx_used - 1);
				(*rx_used)--;
				continue;
			}
			if (elen == 0 || *rx_used < (size_t)elen)
				break;

			if (rx_buf[0] == H4_EVT && elen >= 6 && rx_buf[1] == 0x0e) {
				uint16_t rop = (uint16_t)(rx_buf[4] | ((uint16_t)rx_buf[5] << 8));
				if (rop == opcode) {
					size_t cp = (size_t)elen < out_cap ? (size_t)elen : out_cap;
					memcpy(out_evt, rx_buf, cp);
					*out_len = cp;
					memmove(rx_buf, rx_buf + elen, *rx_used - (size_t)elen);
					*rx_used -= (size_t)elen;
					return 0;
				}
			}
			memmove(rx_buf, rx_buf + elen, *rx_used - (size_t)elen);
			*rx_used -= (size_t)elen;
		}

		int remain = (int)(deadline - now_ms());
		if (remain <= 0)
			break;
		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		int pr = poll(&pfd, 1, remain);
		if (pr < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (pr == 0)
			continue;
		if (*rx_used >= RX_BUF_SIZE) {
			*rx_used = 0;
			return -1;
		}
		ssize_t n = read(fd, rx_buf + *rx_used, RX_BUF_SIZE - *rx_used);
		if (n < 0) {
			if (errno == EINTR || errno == EAGAIN)
				continue;
			fprintf(stderr, "read failed: %s\n", strerror(errno));
			return -1;
		}
		if (n == 0)
			continue;
		*rx_used += (size_t)n;
	}

	fprintf(stderr, "timeout waiting for cmd complete 0x%04x\n", opcode);
	return -1;
}

static int run_smoke_test(void)
{
	static const uint8_t cmd_reset[]     = { 0x01, 0x03, 0x0c, 0x00 };
	static const uint8_t cmd_read_ver[]  = { 0x01, 0x01, 0x10, 0x00 };
	static const uint8_t cmd_read_bd[]   = { 0x01, 0x09, 0x10, 0x00 };
	static const uint8_t cmd_le_params[] = { 0x01, 0x0b, 0x20, 0x07, 0x00,
						 0x10, 0x00, 0x10, 0x00, 0x00, 0x00 };
	static const uint8_t cmd_le_on[]     = { 0x01, 0x0c, 0x20, 0x02, 0x01, 0x00 };
	static const uint8_t cmd_le_off[]    = { 0x01, 0x0c, 0x20, 0x02, 0x00, 0x00 };

	uint8_t rx_buf[RX_BUF_SIZE];
	size_t rx_used = 0;
	uint8_t evt[300];
	size_t evt_len = 0;
	int rc = 1;

	int fd = open(STPBT_DEV, O_RDWR);
	if (fd < 0) {
		fprintf(stderr, "open %s failed: %s\n", STPBT_DEV, strerror(errno));
		return 1;
	}
	printf("Opened %s OK\n", STPBT_DEV);

	if (h4_send_cmd_wait(fd, cmd_reset, sizeof(cmd_reset), rx_buf, &rx_used,
			     evt, sizeof(evt), &evt_len, 3000) < 0 || evt_len < 7 || evt[6] != 0) {
		fprintf(stderr, "HCI_Reset failed\n");
		goto out;
	}
	printf("HCI_Reset: status=0x%02x (OK)\n", evt[6]);

	if (h4_send_cmd_wait(fd, cmd_read_ver, sizeof(cmd_read_ver), rx_buf, &rx_used,
			     evt, sizeof(evt), &evt_len, 3000) < 0 || evt_len < 15 || evt[6] != 0) {
		fprintf(stderr, "HCI_Read_Local_Version failed\n");
		goto out;
	}
	uint8_t hci_ver = evt[7];
	uint16_t hci_rev = (uint16_t)(evt[8] | ((uint16_t)evt[9] << 8));
	uint8_t lmp_ver = evt[10];
	uint16_t mfg = (uint16_t)(evt[11] | ((uint16_t)evt[12] << 8));
	uint16_t lmp_sub = (uint16_t)(evt[13] | ((uint16_t)evt[14] << 8));
	printf("Local Version: HCI=0x%02x rev=0x%04x LMP=0x%02x mfg=0x%04x LMP_sub=0x%04x\n",
	       hci_ver, hci_rev, lmp_ver, mfg, lmp_sub);

	if (h4_send_cmd_wait(fd, cmd_read_bd, sizeof(cmd_read_bd), rx_buf, &rx_used,
			     evt, sizeof(evt), &evt_len, 3000) < 0 || evt_len < 13 || evt[6] != 0) {
		fprintf(stderr, "HCI_Read_BD_ADDR failed\n");
		goto out;
	}
	int nonzero = 0;
	for (int i = 7; i < 13; i++)
		if (evt[i] != 0 && evt[i] != 0xff)
			nonzero = 1;
	printf("BD_ADDR: %s (masked for privacy)\n", nonzero ? "valid non-zero" : "ZERO/INVALID");

	if (h4_send_cmd_wait(fd, cmd_le_params, sizeof(cmd_le_params), rx_buf, &rx_used,
			     evt, sizeof(evt), &evt_len, 3000) < 0 || evt_len < 7 || evt[6] != 0) {
		fprintf(stderr, "HCI_LE_Set_Scan_Parameters failed\n");
		goto out;
	}
	if (h4_send_cmd_wait(fd, cmd_le_on, sizeof(cmd_le_on), rx_buf, &rx_used,
			     evt, sizeof(evt), &evt_len, 3000) < 0 || evt_len < 7 || evt[6] != 0) {
		fprintf(stderr, "HCI_LE_Set_Scan_Enable(1) failed\n");
		goto out;
	}
	printf("BLE passive scan started (3s)...\n");

	unsigned long adv_events = 0;
	unsigned long adv_reports = 0;
	uint64_t end_ms = now_ms() + 3000;
	while (now_ms() < end_ms) {
		while (rx_used > 0) {
			int elen = h4_expected_len(rx_buf, rx_used, 0);
			if (elen < 0) {
				memmove(rx_buf, rx_buf + 1, rx_used - 1);
				rx_used--;
				continue;
			}
			if (elen == 0 || rx_used < (size_t)elen)
				break;
			if (rx_buf[0] == H4_EVT && rx_buf[1] == 0x3e && elen >= 5 && rx_buf[3] == 0x02) {
				adv_events++;
				adv_reports += rx_buf[4];
			}
			memmove(rx_buf, rx_buf + elen, rx_used - (size_t)elen);
			rx_used -= (size_t)elen;
		}
		int remain = (int)(end_ms - now_ms());
		if (remain <= 0)
			break;
		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		if (poll(&pfd, 1, remain) > 0) {
			ssize_t n = read(fd, rx_buf + rx_used, RX_BUF_SIZE - rx_used);
			if (n > 0)
				rx_used += (size_t)n;
		}
	}

	if (h4_send_cmd_wait(fd, cmd_le_off, sizeof(cmd_le_off), rx_buf, &rx_used,
			     evt, sizeof(evt), &evt_len, 3000) < 0 || evt_len < 7 || evt[6] != 0) {
		fprintf(stderr, "WARN: HCI_LE_Set_Scan_Enable(0) failed\n");
	}
	printf("BLE scan complete: %lu LE Adv Meta events, %lu total reports\n",
	       adv_events, adv_reports);
	rc = 0;

out:
	close(fd);
	printf("Closed %s\n", STPBT_DEV);
	return rc;
}

static int mgmt_send_cmd_wait(int fd, uint16_t opcode, uint16_t index,
			      const void *param, uint16_t param_len,
			      uint8_t *out_status, int timeout_ms)
{
	uint8_t pkt[64];
	if (sizeof(struct xd_mgmt_hdr) + param_len > sizeof(pkt))
		return -1;
	struct xd_mgmt_hdr hdr = {
		.opcode = opcode,
		.index  = index,
		.len    = param_len,
	};
	memcpy(pkt, &hdr, sizeof(hdr));
	if (param_len > 0 && param)
		memcpy(pkt + sizeof(hdr), param, param_len);

	if (write_all(fd, pkt, sizeof(hdr) + param_len) != (ssize_t)(sizeof(hdr) + param_len)) {
		fprintf(stderr, "mgmt write opcode 0x%04x failed: %s\n", opcode, strerror(errno));
		return -1;
	}

	uint64_t deadline = now_ms() + (uint64_t)timeout_ms;
	while (now_ms() < deadline) {
		int remain = (int)(deadline - now_ms());
		if (remain <= 0)
			break;
		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		int pr = poll(&pfd, 1, remain);
		if (pr < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (pr == 0)
			continue;
		uint8_t rx[512];
		ssize_t n = read(fd, rx, sizeof(rx));
		if (n < (ssize_t)sizeof(struct xd_mgmt_hdr))
			continue;
		struct xd_mgmt_hdr rh;
		memcpy(&rh, rx, sizeof(rh));
		if ((rh.opcode == MGMT_EV_CMD_COMPLETE || rh.opcode == MGMT_EV_CMD_STATUS) &&
		    n >= (ssize_t)(sizeof(rh) + 3)) {
			uint16_t rop = (uint16_t)(rx[6] | ((uint16_t)rx[7] << 8));
			if (rop == opcode) {
				*out_status = rx[8];
				return 0;
			}
		}
	}
	fprintf(stderr, "mgmt timeout waiting for opcode 0x%04x\n", opcode);
	return -1;
}

static int run_hci_test(void)
{
	int s = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
	if (s < 0) {
		fprintf(stderr, "socket(AF_BLUETOOTH, BTPROTO_HCI) failed: %s\n", strerror(errno));
		return 1;
	}

	struct xd_hci_dev_info di;
	memset(&di, 0, sizeof(di));
	di.dev_id = 0;
	if (ioctl(s, HCI_DEV_GET, &di) < 0) {
		fprintf(stderr, "HCIGETDEVINFO(0) failed: %s\n", strerror(errno));
		close(s);
		return 1;
	}
	printf("Found %s (dev_id=%u) flags=0x%x type=0x%x\n",
	       di.name, di.dev_id, di.flags, di.type);

	/* Test real Linux kernel Mgmt API (HCI_CHANNEL_CONTROL) owning hci0 */
	int m = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
	if (m < 0) {
		fprintf(stderr, "mgmt socket failed: %s\n", strerror(errno));
		close(s);
		return 1;
	}
	struct xd_sockaddr_hci addr;
	memset(&addr, 0, sizeof(addr));
	addr.hci_family = AF_BLUETOOTH;
	addr.hci_dev = HCI_DEV_NONE;
	addr.hci_channel = HCI_CHANNEL_CONTROL;
	if (bind(m, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		fprintf(stderr, "bind(HCI_CHANNEL_CONTROL) failed: %s\n", strerror(errno));
		close(m);
		close(s);
		return 1;
	}

	uint8_t status = 0xff;
	uint8_t one = 1, zero = 0;
	uint8_t disc_type = 0x06; /* LE Public + Random */

	if (mgmt_send_cmd_wait(m, MGMT_OP_SET_LE, 0, &one, 1, &status, 3000) < 0) {
		close(m);
		close(s);
		return 1;
	}
	printf("MGMT_OP_SET_LE(1): status=0x%02x\n", status);

	if (mgmt_send_cmd_wait(m, MGMT_OP_SET_POWERED, 0, &one, 1, &status, 5000) < 0) {
		close(m);
		close(s);
		return 1;
	}
	printf("MGMT_OP_SET_POWERED(1): status=0x%02x\n", status);

	memset(&di, 0, sizeof(di));
	di.dev_id = 0;
	if (ioctl(s, HCI_DEV_GET, &di) == 0) {
		int nonzero = 0;
		for (int i = 0; i < 6; i++)
			if (di.bdaddr[i] != 0 && di.bdaddr[i] != 0xff)
				nonzero = 1;
		printf("After POWERED(1): %s flags=0x%x acl_mtu=%u acl_pkts=%u sco_mtu=%u sco_pkts=%u bdaddr=%s\n",
		       di.name, di.flags, di.acl_mtu, di.acl_pkts, di.sco_mtu, di.sco_pkts,
		       nonzero ? "valid non-zero" : "ZERO");
		printf("Stats: cmd_tx=%u evt_rx=%u err_rx=%u err_tx=%u\n",
		       di.stat.cmd_tx, di.stat.evt_rx, di.stat.err_rx, di.stat.err_tx);
	}

	if (mgmt_send_cmd_wait(m, MGMT_OP_START_DISCOVERY, 0, &disc_type, 1, &status, 3000) < 0) {
		close(m);
		close(s);
		return 1;
	}
	printf("MGMT_OP_START_DISCOVERY(type=0x%02x): status=0x%02x\n", disc_type, status);
	if (status != 0) {
		disc_type = 0x07;
		if (mgmt_send_cmd_wait(m, MGMT_OP_START_DISCOVERY, 0, &disc_type, 1, &status, 3000) < 0) {
			close(m);
			close(s);
			return 1;
		}
		printf("MGMT_OP_START_DISCOVERY(type=0x%02x): status=0x%02x\n", disc_type, status);
	}

	unsigned long found = 0;
	uint64_t end_ms = now_ms() + 4000;
	while (now_ms() < end_ms) {
		int remain = (int)(end_ms - now_ms());
		if (remain <= 0)
			break;
		struct pollfd pfd = { .fd = m, .events = POLLIN };
		if (poll(&pfd, 1, remain) > 0) {
			uint8_t rx[512];
			ssize_t n = read(m, rx, sizeof(rx));
			if (n >= (ssize_t)sizeof(struct xd_mgmt_hdr)) {
				struct xd_mgmt_hdr rh;
				memcpy(&rh, rx, sizeof(rh));
				if (rh.opcode == MGMT_EV_DEVICE_FOUND) {
					found++;
				} else {
					printf("MGMT_EV: opcode=0x%04x idx=%u len=%u\n",
					       rh.opcode, rh.index, rh.len);
				}
			}
		}
	}

	(void)mgmt_send_cmd_wait(m, MGMT_OP_STOP_DISCOVERY, 0, &disc_type, 1, &status, 3000);
	printf("MGMT_OP_STOP_DISCOVERY(type=0x%02x): status=0x%02x\n", disc_type, status);

	if (found == 0 && disc_type == 0x06) {
		disc_type = 0x07; /* BR/EDR + LE fallback */
		if (mgmt_send_cmd_wait(m, MGMT_OP_START_DISCOVERY, 0, &disc_type, 1, &status, 3000) == 0) {
			printf("MGMT_OP_START_DISCOVERY(type=0x%02x): status=0x%02x\n", disc_type, status);
			end_ms = now_ms() + 4000;
			while (now_ms() < end_ms) {
				int remain = (int)(end_ms - now_ms());
				if (remain <= 0)
					break;
				struct pollfd pfd = { .fd = m, .events = POLLIN };
				if (poll(&pfd, 1, remain) > 0) {
					uint8_t rx[512];
					ssize_t n = read(m, rx, sizeof(rx));
					if (n >= (ssize_t)sizeof(struct xd_mgmt_hdr)) {
						struct xd_mgmt_hdr rh;
						memcpy(&rh, rx, sizeof(rh));
						if (rh.opcode == MGMT_EV_DEVICE_FOUND)
							found++;
						else
							printf("MGMT_EV: opcode=0x%04x idx=%u len=%u\n",
							       rh.opcode, rh.index, rh.len);
					}
				}
			}
			(void)mgmt_send_cmd_wait(m, MGMT_OP_STOP_DISCOVERY, 0, &disc_type, 1, &status, 3000);
			printf("MGMT_OP_STOP_DISCOVERY(type=0x%02x): status=0x%02x\n", disc_type, status);
		}
	}

	(void)mgmt_send_cmd_wait(m, MGMT_OP_SET_POWERED, 0, &zero, 1, &status, 3000);
	printf("MGMT_OP_SET_POWERED(0): status=0x%02x\n", status);
	printf("hci0 Mgmt discovery complete: %lu MGMT_EV_DEVICE_FOUND events (details hidden for privacy)\n",
	       found);

	close(m);
	close(s);
	return (found > 0) ? 0 : 1;
}

static void log_h4_summary(const char *dir, const uint8_t *buf, size_t len)
{
	if (len == 0)
		return;
	if (buf[0] == H4_CMD && len >= 3) {
		uint16_t op = (uint16_t)(buf[1] | ((uint16_t)buf[2] << 8));
		if ((op == 0x0c01 || op == 0x2001) && len >= 12) {
			fprintf(stderr, "%s: type=0x01 op=0x%04x len=%zu mask=%02x%02x%02x%02x%02x%02x%02x%02x\n",
				dir, op, len,
				buf[4], buf[5], buf[6], buf[7], buf[8], buf[9], buf[10], buf[11]);
		} else if (op == 0x200b && len >= 11) {
			fprintf(stderr, "%s: type=0x01 op=0x200b len=%zu params=%02x %02x%02x %02x%02x %02x %02x\n",
				dir, len, buf[4], buf[5], buf[6], buf[7], buf[8], buf[9], buf[10]);
		} else if (op == 0x200c && len >= 6) {
			fprintf(stderr, "%s: type=0x01 op=0x200c len=%zu en=%02x dup=%02x\n",
				dir, len, buf[4], buf[5]);
		} else {
			fprintf(stderr, "%s: type=0x01 op=0x%04x len=%zu\n", dir, op, len);
		}
	} else if (buf[0] == H4_EVT && len >= 2) {
		if (buf[1] == 0x3e && len >= 4)
			fprintf(stderr, "%s: type=0x04 ev=0x3e sub=0x%02x len=%zu\n", dir, buf[3], len);
		else if (buf[1] == 0x0e && len >= 7) {
			uint16_t op = (uint16_t)(buf[4] | ((uint16_t)buf[5] << 8));
			fprintf(stderr, "%s: type=0x04 ev=0x0e op=0x%04x status=0x%02x len=%zu\n",
				dir, op, buf[6], len);
		} else {
			fprintf(stderr, "%s: type=0x04 ev=0x%02x len=%zu\n", dir, buf[1], len);
		}
	} else {
		fprintf(stderr, "%s: type=0x%02x len=%zu\n", dir, buf[0], len);
	}
}

static int run_bridge(int debug)
{
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal;
	sa.sa_flags = 0; /* no SA_RESTART so poll() exits immediately */
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);

	int stp_fd = open(STPBT_DEV, O_RDWR);
	if (stp_fd < 0) {
		fprintf(stderr, "open %s failed: %s\n", STPBT_DEV, strerror(errno));
		return 1;
	}
	fprintf(stderr, "xdplus-bt-bridge: opened %s\n", STPBT_DEV);

	int vhci_fd = open(VHCI_DEV, O_RDWR);
	if (vhci_fd < 0) {
		fprintf(stderr, "open %s failed: %s\n", VHCI_DEV, strerror(errno));
		close(stp_fd);
		return 1;
	}
	fprintf(stderr, "xdplus-bt-bridge: opened %s\n", VHCI_DEV);

	/* Immediately create HCI_PRIMARY (0x00) virtual device */
	static const uint8_t create_cmd[2] = { H4_VENDOR, 0x00 };
	if (write_all(vhci_fd, create_cmd, sizeof(create_cmd)) != sizeof(create_cmd)) {
		fprintf(stderr, "failed to create vhci device: %s\n", strerror(errno));
		close(vhci_fd);
		close(stp_fd);
		return 1;
	}

	uint8_t stp_rx[RX_BUF_SIZE];
	size_t stp_used = 0;
	uint8_t vhci_tx[TX_BUF_SIZE];
	int desync_logged = 0;

	struct pollfd pfds[2] = {
		{ .fd = stp_fd,  .events = POLLIN },
		{ .fd = vhci_fd, .events = POLLIN },
	};

	while (!g_stop) {
		int pr = poll(pfds, 2, 500);
		if (pr < 0) {
			if (errno == EINTR)
				continue;
			fprintf(stderr, "poll error: %s\n", strerror(errno));
			break;
		}
		if (pr == 0)
			continue;

		/* /dev/vhci -> /dev/stpbt */
		if (pfds[1].revents & POLLIN) {
			ssize_t n = read(vhci_fd, vhci_tx, sizeof(vhci_tx));
			if (n < 0) {
				if (errno != EINTR && errno != EAGAIN) {
					fprintf(stderr, "vhci read error: %s\n", strerror(errno));
					break;
				}
			} else if (n > 0) {
				if (vhci_tx[0] == H4_VENDOR) {
					if (n >= 4 && vhci_tx[1] == 0x00) {
						uint16_t id = (uint16_t)(vhci_tx[2] | ((uint16_t)vhci_tx[3] << 8));
						fprintf(stderr, "xdplus-bt-bridge: created hci%u\n", id);
						fflush(stderr);
					}
				} else {
					if (debug)
						log_h4_summary("TX", vhci_tx, (size_t)n);
					if (write_all(stp_fd, vhci_tx, (size_t)n) != n) {
						fprintf(stderr, "stpbt write error: %s\n", strerror(errno));
						break;
					}
				}
			}
		}

		/* /dev/stpbt -> /dev/vhci (strict H4 packet framing) */
		if (pfds[0].revents & POLLIN) {
			if (stp_used >= sizeof(stp_rx)) {
				fprintf(stderr, "xdplus-bt-bridge: stpbt rx buffer overflow, resetting\n");
				stp_used = 0;
			}
			ssize_t n = read(stp_fd, stp_rx + stp_used, sizeof(stp_rx) - stp_used);
			if (n < 0) {
				if (errno != EINTR && errno != EAGAIN) {
					fprintf(stderr, "stpbt read error: %s\n", strerror(errno));
					break;
				}
			} else if (n > 0) {
				stp_used += (size_t)n;
				while (stp_used > 0) {
					int elen = h4_expected_len(stp_rx, stp_used, 0);
					if (elen < 0) {
						if (!desync_logged) {
							fprintf(stderr, "xdplus-bt-bridge: desync byte 0x%02x, resyncing\n", stp_rx[0]);
							desync_logged = 1;
						}
						memmove(stp_rx, stp_rx + 1, stp_used - 1);
						stp_used--;
						continue;
					}
					if (elen == 0 || stp_used < (size_t)elen)
						break;
					desync_logged = 0;
					/*
					 * MT6630 firmware quirk: HCI_Read_Local_Supported_Commands
					 * (0x1002) omits standard BT 4.0/4.1 LE command bits even
					 * though the controller implements them, causing Linux
					 * bluetooth.ko to omit LE Advertising Report (0x02) from
					 * LE_Set_Event_Mask (0x2001). Patch commands[26..27] in
					 * flight so the kernel enables LE events natively.
					 */
					if (stp_rx[0] == H4_EVT && elen == 71 && stp_rx[1] == 0x0e &&
					    stp_rx[4] == 0x02 && stp_rx[5] == 0x10 && stp_rx[6] == 0x00) {
						if (debug)
							fprintf(stderr,
								"MT6630 0x1002 commands[25..28] raw=%02x %02x %02x %02x\n",
								stp_rx[7 + 25], stp_rx[7 + 26],
								stp_rx[7 + 27], stp_rx[7 + 28]);
						stp_rx[7 + 26] |= 0x1c; /* LE Scan Params/Enable, Create Conn */
						stp_rx[7 + 27] |= 0x24; /* LE Conn Update, Read Remote Features */
					}
					if (debug)
						log_h4_summary("RX", stp_rx, (size_t)elen);
					if (write_all(vhci_fd, stp_rx, (size_t)elen) != elen) {
						fprintf(stderr, "vhci write error: %s\n", strerror(errno));
						g_stop = 1;
						break;
					}
					memmove(stp_rx, stp_rx + elen, stp_used - (size_t)elen);
					stp_used -= (size_t)elen;
				}
			}
		}

		if ((pfds[0].revents | pfds[1].revents) & (POLLERR | POLLHUP)) {
			fprintf(stderr, "xdplus-bt-bridge: fd hangup/error (stp=0x%x vhci=0x%x)\n",
				pfds[0].revents, pfds[1].revents);
			break;
		}
	}

	fprintf(stderr, "xdplus-bt-bridge: shutting down\n");
	fflush(stderr);
	close(vhci_fd);
	close(stp_fd);
	return 0;
}

int main(int argc, char **argv)
{
	if (argc == 2 && strcmp(argv[1], "--smoke") == 0)
		return run_smoke_test();
	if (argc == 2 && strcmp(argv[1], "--hci-test") == 0)
		return run_hci_test();
	if (argc == 2 && strcmp(argv[1], "--debug") == 0)
		return run_bridge(1);
	if (argc == 1)
		return run_bridge(0);

	fprintf(stderr, "Usage: %s [--debug|--smoke|--hci-test]\n", argv[0]);
	return 2;
}
