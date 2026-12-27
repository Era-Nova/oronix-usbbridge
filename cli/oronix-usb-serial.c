/*
 * oronix-usb-serial - Standalone zero-dependency Linux userspace USB-to-Serial
 * bridge for Oronix UsbBridge (RFC 2217 TCP server & Linux PTY bridge).
 *
 * Pure C11 + Linux kernel <linux/usbdevice_fs.h> + POSIX threads.
 * Supports:
 *   - CDC-ACM (ESP32-S3/C3/C6, RP2040, Arduino Uno R4/Leonardo, STM32 VCP,
 *              WCH CH9102/CH343 in CDC mode)
 *   - WCH CH340 / CH341 / CH9102 / CH343 (fallback)
 *   - Silicon Labs CP210x (CP2102/CP2104/CP2105/CP2108)
 *   - FTDI FT232R / FT232H / FT2232 / FT4232 / FT-X (with 2B status stripping)
 *   - Prolific PL2303 / PL2303HX / PL2303G (HXN)
 *
 * Input modes:
 *   - /dev/bus/usb/BBB/DDD (direct open via janux vusb or host usbfs)
 *   - --fd <N> or $ORONIX_USB_FD (launched via `oronix-usb -e`)
 *
 * Output modes:
 *   - --rfc2217 [host:]port  (default bind 127.0.0.1; rejects non-loopback
 *                             unless --allow-non-loopback is set)
 *   - --pty [symlink_path]   (allocates raw Linux PTY, optional symlink)
 */
#define _XOPEN_SOURCE 700
#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/usbdevice_fs.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/un.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "jx_vusb_proto.h"
#include "jx_vtty_proto.h"

#define ORONIX_USB_SERIAL_VERSION "1.0.0"

#define USB_DESC_DEVICE          0x01U
#define USB_DESC_CONFIG          0x02U
#define USB_DESC_INTERFACE       0x04U
#define USB_DESC_ENDPOINT        0x05U
#define USB_DESC_CS_INTERFACE    0x24U

#define USB_CLASS_COMM           0x02U
#define USB_SUBCLASS_ACM         0x02U
#define USB_CLASS_CDC_DATA       0x0AU

#define USB_MAX_DESC_BYTES       16384U
#define USB_MAX_INTERFACES       32U
#define USB_CTRL_TIMEOUT_MS      2000U
#define USB_BULK_IN_TIMEOUT_MS   50U
#define USB_BULK_OUT_TIMEOUT_MS  2000U
#define USB_BULK_BUF_SIZE        4096U

/* Telnet / RFC 2217 constants */
#define TELNET_IAC               0xFFU
#define TELNET_DONT              0xFEU
#define TELNET_DO                0xFDU
#define TELNET_WONT              0xFCU
#define TELNET_WILL              0xFBU
#define TELNET_SB                0xFAU
#define TELNET_SE                0xF0U

#define TELNET_OPT_BINARY        0U
#define TELNET_OPT_SGA           3U
#define TELNET_OPT_COM_PORT      44U

#define RFC2217_SIGNATURE        0U
#define RFC2217_SET_BAUDRATE     1U
#define RFC2217_SET_DATASIZE     2U
#define RFC2217_SET_PARITY       3U
#define RFC2217_SET_STOPSIZE     4U
#define RFC2217_SET_CONTROL      5U
#define RFC2217_SET_LINESTATE    10U
#define RFC2217_SET_MODEMSTATE   11U
#define RFC2217_PURGE_DATA       12U

#define RFC2217_MAX_SB_LEN       64U
#define RFC2217_SERVER_OFFSET    100U

#define SERIAL_PURGE_RX          1U
#define SERIAL_PURGE_TX          2U
#define SERIAL_PURGE_BOTH        3U

enum serial_driver_type {
    DRV_AUTO = 0,
    DRV_CDC,
    DRV_CH340,
    DRV_CP210X,
    DRV_FTDI,
    DRV_PL2303
};

enum serial_parity {
    PARITY_NONE  = 0,
    PARITY_ODD   = 1,
    PARITY_EVEN  = 2,
    PARITY_MARK  = 3,
    PARITY_SPACE = 4
};

enum serial_stop_bits {
    STOP_1   = 1,
    STOP_2   = 2,
    STOP_1_5 = 3
};

struct serial_line_cfg {
    uint32_t baud;
    uint8_t  data_bits;
    uint8_t  parity;
    uint8_t  stop_bits;
    bool     dtr;
    bool     rts;
};

struct usb_iface_info {
    uint8_t  iface_num;
    uint8_t  iface_class;
    uint8_t  iface_subclass;
    uint8_t  iface_protocol;
    uint8_t  bulk_in_ep;
    uint16_t bulk_in_mps;
    uint8_t  bulk_out_ep;
    uint16_t bulk_out_mps;
    uint8_t  int_in_ep;
    int      cdc_union_data_iface;
};

struct usb_parsed_desc {
    uint16_t vid;
    uint16_t pid;
    uint16_t bcd_device;
    uint8_t  dev_class;
    uint8_t  dev_subclass;
    uint8_t  dev_protocol;
    uint8_t  config_value;
    size_t   num_ifaces;
    struct usb_iface_info ifaces[USB_MAX_INTERFACES];
};

struct usb_serial_device_cfg {
    enum serial_driver_type driver;
    uint16_t vid;
    uint16_t pid;
    int      ctrl_iface;
    int      data_iface;
    uint8_t  bulk_in_ep;
    uint16_t bulk_in_mps;
    uint8_t  bulk_out_ep;
    uint16_t bulk_out_mps;
    bool     ftdi_multi_channel;
    bool     pl2303_is_hxn;
};

struct usb_transport {
    void *ctx;
    int (*control_transfer)(void *ctx, uint8_t bmRequestType, uint8_t bRequest,
                            uint16_t wValue, uint16_t wIndex,
                            void *data, uint16_t wLength, unsigned int timeout_ms);
    int (*bulk_transfer)(void *ctx, uint8_t ep, void *data, int length,
                         unsigned int timeout_ms);
    int (*clear_halt)(void *ctx, uint8_t ep);
    int (*disconnect_and_claim)(void *ctx, int iface);
    int (*release_interface)(void *ctx, int iface);
};

struct usb_serial_handle {
    struct usb_transport transport;
    struct usb_serial_device_cfg dev;
    struct serial_line_cfg line;
    pthread_mutex_t io_mu;
    bool claimed_ctrl;
    bool claimed_data;
};

static volatile sig_atomic_t g_stop_signal = 0;

#ifndef ORONIX_USB_SERIAL_TEST
static void handle_stop_signal(int sig) {
    (void)sig;
    g_stop_signal = 1;
}
#endif

static uint16_t read_le16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static void write_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
    p[2] = (uint8_t)((v >> 16) & 0xFFU);
    p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static uint32_t read_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) |
           ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |
           (uint32_t)p[3];
}

static void write_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)((v >> 24) & 0xFFU);
    p[1] = (uint8_t)((v >> 16) & 0xFFU);
    p[2] = (uint8_t)((v >> 8) & 0xFFU);
    p[3] = (uint8_t)(v & 0xFFU);
}

static const char *driver_name(enum serial_driver_type drv) {
    switch (drv) {
        case DRV_CDC:    return "cdc";
        case DRV_CH340:  return "ch340";
        case DRV_CP210X: return "cp210x";
        case DRV_FTDI:   return "ftdi";
        case DRV_PL2303: return "pl2303";
        case DRV_AUTO:
        default:         return "auto";
    }
}

static bool parse_driver_name(const char *s, enum serial_driver_type *out) {
    if (!s || !*s) return false;
    if (strcmp(s, "auto") == 0)   { *out = DRV_AUTO;   return true; }
    if (strcmp(s, "cdc") == 0 || strcmp(s, "cdc-acm") == 0 || strcmp(s, "acm") == 0) {
        *out = DRV_CDC;
        return true;
    }
    if (strcmp(s, "ch340") == 0 || strcmp(s, "ch341") == 0 || strcmp(s, "ch34x") == 0) {
        *out = DRV_CH340;
        return true;
    }
    if (strcmp(s, "cp210x") == 0 || strcmp(s, "cp2102") == 0 || strcmp(s, "cp2104") == 0) {
        *out = DRV_CP210X;
        return true;
    }
    if (strcmp(s, "ftdi") == 0)   { *out = DRV_FTDI;   return true; }
    if (strcmp(s, "pl2303") == 0) { *out = DRV_PL2303; return true; }
    return false;
}

static void sleep_ms(unsigned int ms) {
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000U);
    ts.tv_nsec = (long)((ms % 1000U) * 1000000UL);
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR) {
        if (g_stop_signal) break;
    }
}

/* -------------------------------------------------------------------------
 * 1. USB Descriptor Parser & Chipset Auto-Detection
 * ------------------------------------------------------------------------- */

static int usb_parse_descriptors(const uint8_t *buf, size_t len, struct usb_parsed_desc *out) {
    if (!buf || !out || len < 18U) return -EINVAL;
    memset(out, 0, sizeof(*out));

    if (buf[0] < 18U || buf[1] != USB_DESC_DEVICE || buf[0] > len) {
        return -EINVAL;
    }

    out->dev_class    = buf[4];
    out->dev_subclass = buf[5];
    out->dev_protocol = buf[6];
    out->vid          = read_le16(buf + 8);
    out->pid          = read_le16(buf + 10);
    out->bcd_device   = read_le16(buf + 12);

    size_t pos = buf[0];
    int config_seen = 0;
    struct usb_iface_info *cur_iface = NULL;
    bool cur_alt_zero = false;

    while (pos + 2U <= len) {
        uint8_t dlen = buf[pos];
        uint8_t dtype = buf[pos + 1U];
        if (dlen < 2U || pos + dlen > len) {
            break;
        }
        const uint8_t *p = buf + pos;

        if (dtype == USB_DESC_CONFIG) {
            if (config_seen > 0) {
                /* Scan only the first configuration descriptor. */
                break;
            }
            config_seen++;
            if (dlen >= 6U) {
                out->config_value = p[5];
            }
            cur_iface = NULL;
            cur_alt_zero = false;
        } else if (dtype == USB_DESC_INTERFACE && dlen >= 9U) {
            uint8_t alt = p[3];
            if (alt == 0U && out->num_ifaces < USB_MAX_INTERFACES) {
                cur_iface = &out->ifaces[out->num_ifaces++];
                memset(cur_iface, 0, sizeof(*cur_iface));
                cur_iface->iface_num = p[2];
                cur_iface->iface_class = p[5];
                cur_iface->iface_subclass = p[6];
                cur_iface->iface_protocol = p[7];
                cur_iface->cdc_union_data_iface = -1;
                cur_alt_zero = true;
            } else {
                cur_iface = NULL;
                cur_alt_zero = false;
            }
        } else if (dtype == USB_DESC_CS_INTERFACE && dlen >= 5U && cur_iface && cur_alt_zero) {
            /* CDC Union Functional Descriptor: subtype 0x06 */
            if (p[2] == 0x06U && p[3] == cur_iface->iface_num) {
                cur_iface->cdc_union_data_iface = (int)p[4];
            }
        } else if (dtype == USB_DESC_ENDPOINT && dlen >= 7U && cur_iface && cur_alt_zero) {
            uint8_t ep_addr = p[2];
            uint8_t attrs = p[3] & 0x03U;
            uint16_t mps = (uint16_t)(read_le16(p + 4) & 0x07FFU);
            if (mps == 0U) mps = 64U;

            if (attrs == 0x02U) { /* Bulk */
                if ((ep_addr & 0x80U) != 0U) {
                    if (cur_iface->bulk_in_ep == 0U) {
                        cur_iface->bulk_in_ep = ep_addr;
                        cur_iface->bulk_in_mps = mps;
                    }
                } else {
                    if (cur_iface->bulk_out_ep == 0U) {
                        cur_iface->bulk_out_ep = ep_addr;
                        cur_iface->bulk_out_mps = mps;
                    }
                }
            } else if (attrs == 0x03U && (ep_addr & 0x80U) != 0U) { /* Interrupt IN */
                if (cur_iface->int_in_ep == 0U) {
                    cur_iface->int_in_ep = ep_addr;
                }
            }
        }

        pos += dlen;
    }

    if (out->config_value == 0U) {
        out->config_value = 1U;
    }

    return 0;
}

static ssize_t read_usbfs_descriptors(int fd, uint8_t *buf, size_t cap) {
    size_t total = 0;
    bool use_read = false;
    while (total < cap) {
        ssize_t n;
        do {
            if (!use_read) {
                n = pread(fd, buf + total, cap - total, (off_t)total);
            } else {
                n = read(fd, buf + total, cap - total);
            }
        } while (n < 0 && errno == EINTR);

        if (n < 0) {
            if (!use_read && (errno == ESPIPE || errno == EINVAL) && total == 0U) {
                if (lseek(fd, 0, SEEK_SET) == (off_t)-1 && errno != ESPIPE) {
                    return -errno;
                }
                use_read = true;
                continue;
            }
            if (total > 0U) break;
            return -errno;
        }
        if (n == 0) break;
        total += (size_t)n;
    }
    return (ssize_t)total;
}

static const struct usb_iface_info *find_iface_by_num(const struct usb_parsed_desc *desc, int iface_num) {
    for (size_t i = 0; i < desc->num_ifaces; i++) {
        if ((int)desc->ifaces[i].iface_num == iface_num) {
            return &desc->ifaces[i];
        }
    }
    return NULL;
}

static bool find_cdc_pair(
        const struct usb_parsed_desc *desc,
        int forced_iface,
        const struct usb_iface_info **ctrl_out,
        const struct usb_iface_info **data_out) {
    for (size_t i = 0; i < desc->num_ifaces; i++) {
        const struct usb_iface_info *ci = &desc->ifaces[i];
        if (ci->iface_class != USB_CLASS_COMM || ci->iface_subclass != USB_SUBCLASS_ACM) {
            continue;
        }
        const struct usb_iface_info *di = NULL;
        if (ci->cdc_union_data_iface >= 0) {
            const struct usb_iface_info *cand = find_iface_by_num(desc, ci->cdc_union_data_iface);
            if (cand && cand->bulk_in_ep && cand->bulk_out_ep) {
                di = cand;
            }
        }
        if (!di) {
            /* Fallback: next interface with CDC Data class (0x0A) or bulk IN+OUT */
            for (size_t j = i + 1U; j < desc->num_ifaces; j++) {
                const struct usb_iface_info *cand = &desc->ifaces[j];
                if (cand->iface_class == USB_CLASS_CDC_DATA && cand->bulk_in_ep && cand->bulk_out_ep) {
                    di = cand;
                    break;
                }
            }
        }
        if (!di) {
            for (size_t j = 0; j < desc->num_ifaces; j++) {
                const struct usb_iface_info *cand = &desc->ifaces[j];
                if (cand->iface_class == USB_CLASS_CDC_DATA && cand->bulk_in_ep && cand->bulk_out_ep) {
                    di = cand;
                    break;
                }
            }
        }
        if (!di && ci->bulk_in_ep && ci->bulk_out_ep) {
            di = ci;
        }
        if (!di) continue;

        if (forced_iface >= 0 &&
            (int)ci->iface_num != forced_iface &&
            (int)di->iface_num != forced_iface) {
            continue;
        }
        *ctrl_out = ci;
        *data_out = di;
        return true;
    }
    return false;
}

static const struct usb_iface_info *find_bulk_iface(const struct usb_parsed_desc *desc, int forced_iface) {
    if (forced_iface >= 0) {
        const struct usb_iface_info *fi = find_iface_by_num(desc, forced_iface);
        if (fi && fi->bulk_in_ep && fi->bulk_out_ep) return fi;
        return NULL;
    }
    for (size_t i = 0; i < desc->num_ifaces; i++) {
        if (desc->ifaces[i].bulk_in_ep && desc->ifaces[i].bulk_out_ep) {
            return &desc->ifaces[i];
        }
    }
    return NULL;
}

static int usb_serial_probe_device(
        const struct usb_parsed_desc *desc,
        enum serial_driver_type forced_drv,
        int forced_iface,
        struct usb_serial_device_cfg *out) {
    if (!desc || !out) return -EINVAL;
    memset(out, 0, sizeof(*out));
    out->vid = desc->vid;
    out->pid = desc->pid;

    enum serial_driver_type drv = forced_drv;
    const struct usb_iface_info *ctrl_if = NULL;
    const struct usb_iface_info *data_if = NULL;

    if (drv == DRV_AUTO) {
        /* 1. FTDI */
        if (desc->vid == 0x0403U &&
            (desc->pid == 0x6001U || desc->pid == 0x6010U || desc->pid == 0x6011U ||
             desc->pid == 0x6014U || desc->pid == 0x6015U)) {
            drv = DRV_FTDI;
        }
        /* 2. Silicon Labs CP210x */
        else if (desc->vid == 0x10C4U &&
                 (desc->pid == 0xEA60U || desc->pid == 0xEA70U || desc->pid == 0xEA71U)) {
            drv = DRV_CP210X;
        }
        /* 3. Prolific PL2303 */
        else if (desc->vid == 0x067BU &&
                 (desc->pid == 0x2303U || desc->pid == 0x23A3U || desc->pid == 0x23C3U)) {
            drv = DRV_PL2303;
        }
        /* 4. WCH CH343 (1a86:55d3) / CH9102 (1a86:55d4): probe CDC-ACM first, fallback CH34x */
        else if (desc->vid == 0x1A86U && (desc->pid == 0x55D3U || desc->pid == 0x55D4U)) {
            if (find_cdc_pair(desc, forced_iface, &ctrl_if, &data_if)) {
                drv = DRV_CDC;
            } else {
                drv = DRV_CH340;
            }
        }
        /* 5. WCH CH340 / CH341 */
        else if (desc->vid == 0x1A86U &&
                 (desc->pid == 0x7523U || desc->pid == 0x5523U || desc->pid == 0x7522U)) {
            drv = DRV_CH340;
        }
        /* 6. Generic CDC-ACM (ESP32-S3/C3/C6, RP2040, Arduino, STM32 VCP, etc.) */
        else if (find_cdc_pair(desc, forced_iface, &ctrl_if, &data_if)) {
            drv = DRV_CDC;
        } else {
            return -ENODEV;
        }
    }

    if (drv == DRV_CDC) {
        if (!ctrl_if || !data_if) {
            if (!find_cdc_pair(desc, forced_iface, &ctrl_if, &data_if)) {
                /* Forced --driver cdc fallback to bulk interface */
                data_if = find_bulk_iface(desc, forced_iface);
                ctrl_if = data_if;
            }
        }
    } else {
        data_if = find_bulk_iface(desc, forced_iface);
        ctrl_if = data_if;
    }

    if (!ctrl_if || !data_if || data_if->bulk_in_ep == 0U || data_if->bulk_out_ep == 0U) {
        return -ENODEV;
    }

    out->driver = drv;
    out->ctrl_iface = (int)ctrl_if->iface_num;
    out->data_iface = (int)data_if->iface_num;
    out->bulk_in_ep = data_if->bulk_in_ep;
    out->bulk_in_mps = data_if->bulk_in_mps ? data_if->bulk_in_mps : 64U;
    out->bulk_out_ep = data_if->bulk_out_ep;
    out->bulk_out_mps = data_if->bulk_out_mps ? data_if->bulk_out_mps : 64U;
    out->ftdi_multi_channel = (desc->vid == 0x0403U &&
                               (desc->pid == 0x6010U || desc->pid == 0x6011U)) ||
                              (desc->num_ifaces > 1U && drv == DRV_FTDI);
    out->pl2303_is_hxn = (desc->vid == 0x067BU &&
                          (desc->pid == 0x23A3U || desc->pid == 0x23C3U));
    return 0;
}

/* -------------------------------------------------------------------------
 * 2. Chipset Control Packet Builders & FTDI RX Status Stripper
 * ------------------------------------------------------------------------- */

static uint8_t cdc_stop_code(uint8_t stop_bits) {
    if (stop_bits == STOP_1_5) return 1U;
    if (stop_bits == STOP_2)   return 2U;
    return 0U; /* 1 stop bit */
}

static void cdc_encode_line_coding(const struct serial_line_cfg *cfg, uint8_t out[7]) {
    write_le32(out, cfg->baud);
    out[4] = cdc_stop_code(cfg->stop_bits);
    out[5] = (cfg->parity <= PARITY_SPACE) ? cfg->parity : PARITY_NONE;
    out[6] = (cfg->data_bits >= 5U && cfg->data_bits <= 8U) ? cfg->data_bits : 8U;
}

static uint16_t cdc_encode_ctrl_line_state(bool dtr, bool rts) {
    return (uint16_t)((dtr ? 0x0001U : 0U) | (rts ? 0x0002U : 0U));
}

/*
 * CH340/CH341 prescaler & divisor calculation matching Linux ch341.c.
 * Returns wIndex for vendor write register 0x1312:
 *   low byte  = 0x80 | prescaler (0..3, or 7 for 12 MHz fast mode)
 *   high byte = 256 - divisor
 */
static uint16_t ch340_calc_baud_windex(uint32_t baud) {
    if (baud < 50U) baud = 50U;
    if (baud > 3000000U) baud = 3000000U;

    struct {
        uint8_t  reg_lo;
        uint32_t clk_hz;
        uint32_t min_div;
    } modes[] = {
        { 0x83U, 6000000U,  12U }, /* ps=3: 23.5k..500k (115200->0xCC83, 460800->0xF383) */
        { 0x87U, 12000000U, 4U  }, /* ps=3,fast: >460.8k (921600->0xF387, 1.5M->0xF887) */
        { 0x82U, 750000U,   2U  }, /* ps=2: 2.9k..23.5k (9600->0xB282) */
        { 0x81U, 93750U,    2U  }, /* ps=1: 368..2.9k (1200->0xB281) */
        { 0x80U, 11719U,    2U  }  /* ps=0: 46..367 (300->0xD980) */
    };

    uint8_t best_lo = 0x83U;
    uint32_t best_div = 52U;
    uint64_t best_err = UINT64_MAX;

    for (size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
        uint64_t div = ((uint64_t)modes[i].clk_hz + ((uint64_t)baud / 2ULL)) / (uint64_t)baud;
        if (div < modes[i].min_div || div > 256ULL) continue;
        uint64_t actual = (uint64_t)modes[i].clk_hz / div;
        uint64_t diff = (actual > baud) ? (actual - baud) : (baud - actual);
        /* Scale error relative to baud; prefer standard 6 MHz mode on ties. */
        uint64_t rel_err = (diff * 1000000ULL) / (uint64_t)baud;
        if (rel_err < best_err) {
            best_err = rel_err;
            best_lo = modes[i].reg_lo;
            best_div = (uint32_t)div;
            if (rel_err <= 2000ULL && i == 0U) {
                /* <= 0.2% error on standard 6 MHz prescaler: universally supported */
                break;
            }
        }
    }

    uint8_t reg_hi = (uint8_t)((256U - best_div) & 0xFFU);
    return (uint16_t)(((uint16_t)reg_hi << 8) | (uint16_t)best_lo);
}

static uint16_t ch340_encode_lcr(const struct serial_line_cfg *cfg) {
    uint8_t lcr = 0x80U | 0x40U; /* RX + TX enable */
    switch (cfg->data_bits) {
        case 5: lcr |= 0x00U; break;
        case 6: lcr |= 0x01U; break;
        case 7: lcr |= 0x02U; break;
        case 8:
        default: lcr |= 0x03U; break;
    }
    if (cfg->stop_bits == STOP_2) {
        lcr |= 0x04U;
    }
    switch (cfg->parity) {
        case PARITY_ODD:   lcr |= 0x08U; break;
        case PARITY_EVEN:  lcr |= 0x08U | 0x10U; break;
        case PARITY_MARK:  lcr |= 0x08U | 0x20U; break;
        case PARITY_SPACE: lcr |= 0x08U | 0x10U | 0x20U; break;
        case PARITY_NONE:
        default: break;
    }
    return (uint16_t)lcr;
}

static uint16_t ch340_encode_modem_ctrl(bool dtr, bool rts) {
    uint8_t bits = (uint8_t)((dtr ? 0x20U : 0U) | (rts ? 0x40U : 0U));
    return (uint16_t)((~bits) & 0xFFU);
}

static uint16_t cp210x_encode_line_ctl(const struct serial_line_cfg *cfg) {
    uint16_t db = (cfg->data_bits >= 5U && cfg->data_bits <= 8U) ? cfg->data_bits : 8U;
    uint16_t par = (cfg->parity <= PARITY_SPACE) ? cfg->parity : PARITY_NONE;
    uint16_t stop = cdc_stop_code(cfg->stop_bits);
    return (uint16_t)((db << 8) | (par << 4) | stop);
}

static uint16_t cp210x_encode_mhs(bool dtr, bool rts) {
    return (uint16_t)((dtr ? 0x0001U : 0U) | (rts ? 0x0002U : 0U) | 0x0300U);
}

/*
 * FTDI 3 MHz base clock + 1/8 sub-integer fractional divisor encoding.
 * Matches FTDI AN232B-05 and Linux ftdi_232bm_baud_to_divisor().
 */
static void ftdi_encode_baud(
        uint32_t baud,
        uint16_t channel_index,
        bool multi_channel,
        uint16_t *wValue_out,
        uint16_t *wIndex_out) {
    static const uint8_t frac_code[8] = { 0, 3, 2, 4, 1, 5, 6, 7 };
    if (baud < 183U) baud = 183U;

    uint32_t encoded;
    if (baud >= 2500000U) {
        encoded = 0U; /* 3,000,000 baud */
    } else if (baud >= 1750000U) {
        encoded = 1U; /* 2,000,000 baud */
    } else {
        uint64_t div8 = (24000000ULL + ((uint64_t)baud / 2ULL)) / (uint64_t)baud;
        if (div8 < 16ULL) {
            encoded = 2U; /* 1,500,000 baud (div=2.0) */
        } else {
            uint32_t int_div = (uint32_t)(div8 / 8ULL);
            uint32_t frac = (uint32_t)(div8 % 8ULL);
            if (int_div > 0x3FFFU) {
                int_div = 0x3FFFU;
                frac = 0U;
            }
            encoded = (int_div & 0x3FFFU) | ((uint32_t)frac_code[frac] << 14);
        }
    }

    *wValue_out = (uint16_t)(encoded & 0xFFFFU);
    uint16_t idx_hi = (uint16_t)((encoded >> 16) & 0xFFU);
    if (multi_channel) {
        *wIndex_out = (uint16_t)((idx_hi << 8) | (channel_index & 0xFFU));
    } else {
        *wIndex_out = idx_hi;
    }
}

static uint16_t ftdi_encode_data(const struct serial_line_cfg *cfg) {
    uint16_t db = (cfg->data_bits >= 5U && cfg->data_bits <= 8U) ? cfg->data_bits : 8U;
    uint16_t par = (cfg->parity <= PARITY_SPACE) ? cfg->parity : PARITY_NONE;
    uint16_t stop = cdc_stop_code(cfg->stop_bits);
    return (uint16_t)(db | (par << 8) | (stop << 11));
}

static uint16_t ftdi_encode_modem_ctrl(bool dtr, bool rts) {
    return (uint16_t)((dtr ? 0x0001U : 0U) | (rts ? 0x0002U : 0U) | 0x0300U);
}

/*
 * Strip FTDI's 2-byte modem/line status prefix from every USB packet chunk.
 */
static size_t ftdi_strip_status_headers(
        const uint8_t *in,
        size_t in_len,
        size_t packet_size,
        uint8_t *out,
        size_t out_cap) {
    if (!in || !out || in_len <= 2U || out_cap == 0U) return 0U;
    if (packet_size < 3U) packet_size = 64U;

    size_t out_pos = 0U;
    size_t offset = 0U;
    while (offset < in_len) {
        size_t chunk = in_len - offset;
        if (chunk > packet_size) chunk = packet_size;
        if (chunk > 2U) {
            size_t payload = chunk - 2U;
            if (payload > out_cap - out_pos) {
                payload = out_cap - out_pos;
            }
            if (payload > 0U) {
                memcpy(out + out_pos, in + offset + 2U, payload);
                out_pos += payload;
            }
        }
        offset += chunk;
    }
    return out_pos;
}

/* -------------------------------------------------------------------------
 * 3. Chipset Runtime Operations (using usb_transport)
 * ------------------------------------------------------------------------- */

static int serial_apply_line_coding_locked(struct usb_serial_handle *h) {
    struct usb_transport *t = &h->transport;
    uint16_t ctrl_if = (uint16_t)h->dev.ctrl_iface;

    switch (h->dev.driver) {
        case DRV_CDC: {
            uint8_t buf[7];
            cdc_encode_line_coding(&h->line, buf);
            int rc = t->control_transfer(t->ctx, 0x21U, 0x20U, 0x0000U, ctrl_if,
                                         buf, sizeof(buf), USB_CTRL_TIMEOUT_MS);
            return (rc < 0) ? rc : 0;
        }
        case DRV_CH340: {
            uint16_t baud_idx = ch340_calc_baud_windex(h->line.baud);
            int rc = t->control_transfer(t->ctx, 0x40U, 0x9AU, 0x1312U, baud_idx,
                                         NULL, 0U, USB_CTRL_TIMEOUT_MS);
            if (rc < 0) return rc;
            rc = t->control_transfer(t->ctx, 0x40U, 0x9AU, 0x0F2CU, 0x0007U,
                                     NULL, 0U, USB_CTRL_TIMEOUT_MS);
            if (rc < 0) return rc;
            uint16_t lcr = ch340_encode_lcr(&h->line);
            rc = t->control_transfer(t->ctx, 0x40U, 0x9AU, 0x2518U, lcr,
                                     NULL, 0U, USB_CTRL_TIMEOUT_MS);
            return (rc < 0) ? rc : 0;
        }
        case DRV_CP210X: {
            uint8_t baud_le[4];
            write_le32(baud_le, h->line.baud);
            int rc = t->control_transfer(t->ctx, 0x41U, 0x1EU, 0x0000U, ctrl_if,
                                         baud_le, sizeof(baud_le), USB_CTRL_TIMEOUT_MS);
            if (rc < 0) return rc;
            uint16_t lctl = cp210x_encode_line_ctl(&h->line);
            rc = t->control_transfer(t->ctx, 0x41U, 0x03U, lctl, ctrl_if,
                                     NULL, 0U, USB_CTRL_TIMEOUT_MS);
            return (rc < 0) ? rc : 0;
        }
        case DRV_FTDI: {
            uint16_t ch = (uint16_t)(h->dev.ctrl_iface + 1);
            uint16_t wval = 0, widx = 0;
            ftdi_encode_baud(h->line.baud, ch, h->dev.ftdi_multi_channel, &wval, &widx);
            int rc = t->control_transfer(t->ctx, 0x40U, 0x03U, wval, widx,
                                         NULL, 0U, USB_CTRL_TIMEOUT_MS);
            if (rc < 0) return rc;
            uint16_t data_val = ftdi_encode_data(&h->line);
            rc = t->control_transfer(t->ctx, 0x40U, 0x04U, data_val, ch,
                                     NULL, 0U, USB_CTRL_TIMEOUT_MS);
            return (rc < 0) ? rc : 0;
        }
        case DRV_PL2303: {
            uint8_t buf[7];
            cdc_encode_line_coding(&h->line, buf);
            int rc = t->control_transfer(t->ctx, 0x21U, 0x20U, 0x0000U, ctrl_if,
                                         buf, sizeof(buf), USB_CTRL_TIMEOUT_MS);
            return (rc < 0) ? rc : 0;
        }
        default:
            return -EINVAL;
    }
}

static int serial_apply_modem_ctrl_locked(struct usb_serial_handle *h) {
    struct usb_transport *t = &h->transport;
    uint16_t ctrl_if = (uint16_t)h->dev.ctrl_iface;

    switch (h->dev.driver) {
        case DRV_CDC:
        case DRV_PL2303: {
            uint16_t wval = cdc_encode_ctrl_line_state(h->line.dtr, h->line.rts);
            int rc = t->control_transfer(t->ctx, 0x21U, 0x22U, wval, ctrl_if,
                                         NULL, 0U, USB_CTRL_TIMEOUT_MS);
            return (rc < 0) ? rc : 0;
        }
        case DRV_CH340: {
            uint16_t wval = ch340_encode_modem_ctrl(h->line.dtr, h->line.rts);
            int rc = t->control_transfer(t->ctx, 0x40U, 0xA4U, wval, 0x0000U,
                                         NULL, 0U, USB_CTRL_TIMEOUT_MS);
            return (rc < 0) ? rc : 0;
        }
        case DRV_CP210X: {
            uint16_t wval = cp210x_encode_mhs(h->line.dtr, h->line.rts);
            int rc = t->control_transfer(t->ctx, 0x41U, 0x07U, wval, ctrl_if,
                                         NULL, 0U, USB_CTRL_TIMEOUT_MS);
            return (rc < 0) ? rc : 0;
        }
        case DRV_FTDI: {
            uint16_t ch = (uint16_t)(h->dev.ctrl_iface + 1);
            uint16_t wval = ftdi_encode_modem_ctrl(h->line.dtr, h->line.rts);
            int rc = t->control_transfer(t->ctx, 0x40U, 0x01U, wval, ch,
                                         NULL, 0U, USB_CTRL_TIMEOUT_MS);
            return (rc < 0) ? rc : 0;
        }
        default:
            return -EINVAL;
    }
}

static int serial_init_device(struct usb_serial_handle *h) {
    struct usb_transport *t = &h->transport;
    int rc = t->disconnect_and_claim(t->ctx, h->dev.ctrl_iface);
    if (rc < 0) return rc;
    h->claimed_ctrl = true;

    if (h->dev.data_iface != h->dev.ctrl_iface) {
        rc = t->disconnect_and_claim(t->ctx, h->dev.data_iface);
        if (rc < 0) {
            t->release_interface(t->ctx, h->dev.ctrl_iface);
            h->claimed_ctrl = false;
            return rc;
        }
        h->claimed_data = true;
    }

    pthread_mutex_lock(&h->io_mu);
    uint16_t ctrl_if = (uint16_t)h->dev.ctrl_iface;
    switch (h->dev.driver) {
        case DRV_CH340:
            rc = t->control_transfer(t->ctx, 0x40U, 0xA1U, 0x0000U, 0x0000U,
                                     NULL, 0U, USB_CTRL_TIMEOUT_MS);
            break;
        case DRV_CP210X:
            rc = t->control_transfer(t->ctx, 0x41U, 0x00U, 0x0001U, ctrl_if,
                                     NULL, 0U, USB_CTRL_TIMEOUT_MS);
            break;
        case DRV_FTDI: {
            uint16_t ch = (uint16_t)(h->dev.ctrl_iface + 1);
            rc = t->control_transfer(t->ctx, 0x40U, 0x00U, 0x0000U, ch,
                                     NULL, 0U, USB_CTRL_TIMEOUT_MS);
            break;
        }
        case DRV_PL2303:
            if (h->dev.pl2303_is_hxn) {
                (void)t->control_transfer(t->ctx, 0x40U, 0x80U, 0x0007U, 0x0003U,
                                          NULL, 0U, USB_CTRL_TIMEOUT_MS);
            } else {
                (void)t->control_transfer(t->ctx, 0x40U, 0x01U, 0x0008U, 0x0000U,
                                          NULL, 0U, USB_CTRL_TIMEOUT_MS);
                (void)t->control_transfer(t->ctx, 0x40U, 0x01U, 0x0009U, 0x0000U,
                                          NULL, 0U, USB_CTRL_TIMEOUT_MS);
            }
            rc = 0;
            break;
        case DRV_CDC:
        default:
            rc = 0;
            break;
    }

    if (rc >= 0) {
        rc = serial_apply_line_coding_locked(h);
    }
    if (rc >= 0) {
        rc = serial_apply_modem_ctrl_locked(h);
    }
    pthread_mutex_unlock(&h->io_mu);

    if (rc < 0) {
        if (h->claimed_data) {
            t->release_interface(t->ctx, h->dev.data_iface);
            h->claimed_data = false;
        }
        if (h->claimed_ctrl) {
            t->release_interface(t->ctx, h->dev.ctrl_iface);
            h->claimed_ctrl = false;
        }
        return rc;
    }
    return 0;
}

static void serial_close_device(struct usb_serial_handle *h) {
    struct usb_transport *t = &h->transport;
    if (h->dev.driver == DRV_CP210X && h->claimed_ctrl) {
        pthread_mutex_lock(&h->io_mu);
        (void)t->control_transfer(t->ctx, 0x41U, 0x00U, 0x0000U,
                                  (uint16_t)h->dev.ctrl_iface,
                                  NULL, 0U, 500U);
        pthread_mutex_unlock(&h->io_mu);
    }
    if (h->claimed_data) {
        t->release_interface(t->ctx, h->dev.data_iface);
        h->claimed_data = false;
    }
    if (h->claimed_ctrl) {
        t->release_interface(t->ctx, h->dev.ctrl_iface);
        h->claimed_ctrl = false;
    }
}

static struct serial_line_cfg serial_get_line_cfg(struct usb_serial_handle *h) {
    pthread_mutex_lock(&h->io_mu);
    struct serial_line_cfg snap = h->line;
    pthread_mutex_unlock(&h->io_mu);
    return snap;
}

static int serial_set_baud(struct usb_serial_handle *h, uint32_t baud) {
    pthread_mutex_lock(&h->io_mu);
    h->line.baud = baud;
    int rc = serial_apply_line_coding_locked(h);
    pthread_mutex_unlock(&h->io_mu);
    return rc;
}

static int serial_set_line_coding(struct usb_serial_handle *h, const struct serial_line_cfg *cfg) {
    pthread_mutex_lock(&h->io_mu);
    h->line.baud = cfg->baud;
    h->line.data_bits = cfg->data_bits;
    h->line.parity = cfg->parity;
    h->line.stop_bits = cfg->stop_bits;
    int rc = serial_apply_line_coding_locked(h);
    pthread_mutex_unlock(&h->io_mu);
    return rc;
}

static int serial_set_modem_ctrl(struct usb_serial_handle *h, bool dtr, bool rts) {
    pthread_mutex_lock(&h->io_mu);
    h->line.dtr = dtr;
    h->line.rts = rts;
    int rc = serial_apply_modem_ctrl_locked(h);
    pthread_mutex_unlock(&h->io_mu);
    return rc;
}

static int serial_purge(struct usb_serial_handle *h, uint8_t mask) {
    struct usb_transport *t = &h->transport;
    pthread_mutex_lock(&h->io_mu);
    int rc = 0;
    switch (h->dev.driver) {
        case DRV_FTDI: {
            uint16_t ch = (uint16_t)(h->dev.ctrl_iface + 1);
            if (mask & SERIAL_PURGE_RX) {
                rc = t->control_transfer(t->ctx, 0x40U, 0x00U, 0x0001U, ch,
                                         NULL, 0U, USB_CTRL_TIMEOUT_MS);
            }
            if (rc >= 0 && (mask & SERIAL_PURGE_TX)) {
                rc = t->control_transfer(t->ctx, 0x40U, 0x00U, 0x0002U, ch,
                                         NULL, 0U, USB_CTRL_TIMEOUT_MS);
            }
            break;
        }
        case DRV_CP210X: {
            uint16_t p = 0;
            if (mask & SERIAL_PURGE_RX) p |= 0x000AU;
            if (mask & SERIAL_PURGE_TX) p |= 0x0005U;
            if (p != 0U) {
                rc = t->control_transfer(t->ctx, 0x41U, 0x12U, p,
                                         (uint16_t)h->dev.ctrl_iface,
                                         NULL, 0U, USB_CTRL_TIMEOUT_MS);
            }
            break;
        }
        case DRV_PL2303:
            if (h->dev.pl2303_is_hxn) {
                uint16_t p = (uint16_t)(mask & 0x03U);
                if (p != 0U) {
                    (void)t->control_transfer(t->ctx, 0x40U, 0x80U, 0x0007U, p,
                                              NULL, 0U, USB_CTRL_TIMEOUT_MS);
                }
            } else {
                if (mask & SERIAL_PURGE_RX) {
                    (void)t->control_transfer(t->ctx, 0x40U, 0x01U, 0x0008U, 0x0000U,
                                              NULL, 0U, USB_CTRL_TIMEOUT_MS);
                }
                if (mask & SERIAL_PURGE_TX) {
                    (void)t->control_transfer(t->ctx, 0x40U, 0x01U, 0x0009U, 0x0000U,
                                              NULL, 0U, USB_CTRL_TIMEOUT_MS);
                }
            }
            rc = 0;
            break;
        default:
            rc = 0;
            break;
    }
    pthread_mutex_unlock(&h->io_mu);
    return (rc < 0) ? rc : 0;
}

static int serial_write_all(struct usb_serial_handle *h, const uint8_t *data, size_t len) {
    struct usb_transport *t = &h->transport;
    size_t sent = 0U;
    while (sent < len) {
        size_t chunk = len - sent;
        if (chunk > USB_BULK_BUF_SIZE) chunk = USB_BULK_BUF_SIZE;

        pthread_mutex_lock(&h->io_mu);
        int rc = t->bulk_transfer(t->ctx, h->dev.bulk_out_ep,
                                  (void *)(data + sent), (int)chunk,
                                  USB_BULK_OUT_TIMEOUT_MS);
        if (rc == -EPIPE && t->clear_halt) {
            (void)t->clear_halt(t->ctx, h->dev.bulk_out_ep);
            rc = t->bulk_transfer(t->ctx, h->dev.bulk_out_ep,
                                  (void *)(data + sent), (int)chunk,
                                  USB_BULK_OUT_TIMEOUT_MS);
        }
        pthread_mutex_unlock(&h->io_mu);

        if (rc < 0) return rc;
        if (rc == 0) return -EIO;
        sent += (size_t)rc;
    }
    return 0;
}

static int serial_read_chunk(
        struct usb_serial_handle *h,
        uint8_t *out,
        size_t out_cap,
        unsigned int timeout_ms) {
    uint8_t raw[USB_BULK_BUF_SIZE];
    size_t req_len = out_cap;
    if (req_len > sizeof(raw)) req_len = sizeof(raw);
    if (h->dev.driver == DRV_FTDI && h->dev.bulk_in_mps >= 3U) {
        /* Align FTDI bulk IN length to packet_size boundary when possible. */
        size_t mps = h->dev.bulk_in_mps;
        if (req_len < mps && sizeof(raw) >= mps) req_len = mps;
        else if (req_len >= mps) req_len = (req_len / mps) * mps;
    }

    int rc = h->transport.bulk_transfer(h->transport.ctx, h->dev.bulk_in_ep,
                                        raw, (int)req_len, timeout_ms);
    if (rc == -EPIPE && h->transport.clear_halt) {
        pthread_mutex_lock(&h->io_mu);
        (void)h->transport.clear_halt(h->transport.ctx, h->dev.bulk_in_ep);
        pthread_mutex_unlock(&h->io_mu);
        return 0;
    }
    if (rc <= 0) return rc;

    if (h->dev.driver == DRV_FTDI) {
        size_t stripped = ftdi_strip_status_headers(raw, (size_t)rc,
                                                    h->dev.bulk_in_mps, out, out_cap);
        return (int)stripped;
    }

    size_t copy_len = ((size_t)rc > out_cap) ? out_cap : (size_t)rc;
    memcpy(out, raw, copy_len);
    return (int)copy_len;
}

/* -------------------------------------------------------------------------
 * 4. Linux usbfs Transport Implementation
 * ------------------------------------------------------------------------- */

#ifndef ORONIX_USB_SERIAL_TEST
struct usbfs_ctx {
    int fd;
};

static int usbfs_control_transfer(
        void *vctx,
        uint8_t bmRequestType,
        uint8_t bRequest,
        uint16_t wValue,
        uint16_t wIndex,
        void *data,
        uint16_t wLength,
        unsigned int timeout_ms) {
    struct usbfs_ctx *ctx = (struct usbfs_ctx *)vctx;
    struct usbdevfs_ctrltransfer ctrl;
    memset(&ctrl, 0, sizeof(ctrl));
    ctrl.bRequestType = bmRequestType;
    ctrl.bRequest = bRequest;
    ctrl.wValue = wValue;
    ctrl.wIndex = wIndex;
    ctrl.wLength = wLength;
    ctrl.timeout = timeout_ms;
    ctrl.data = data;

    int rc;
    do {
        rc = ioctl(ctx->fd, USBDEVFS_CONTROL, &ctrl);
    } while (rc < 0 && errno == EINTR);
    return (rc < 0) ? -errno : rc;
}

static int usbfs_bulk_transfer(
        void *vctx,
        uint8_t ep,
        void *data,
        int length,
        unsigned int timeout_ms) {
    struct usbfs_ctx *ctx = (struct usbfs_ctx *)vctx;
    struct usbdevfs_bulktransfer bulk;
    memset(&bulk, 0, sizeof(bulk));
    bulk.ep = ep;
    bulk.len = (unsigned int)length;
    bulk.timeout = timeout_ms;
    bulk.data = data;

    int rc;
    do {
        rc = ioctl(ctx->fd, USBDEVFS_BULK, &bulk);
    } while (rc < 0 && errno == EINTR && !g_stop_signal);
    return (rc < 0) ? -errno : rc;
}

static int usbfs_clear_halt(void *vctx, uint8_t ep) {
    struct usbfs_ctx *ctx = (struct usbfs_ctx *)vctx;
    unsigned int ep_u = ep;
    int rc;
    do {
        rc = ioctl(ctx->fd, USBDEVFS_CLEAR_HALT, &ep_u);
    } while (rc < 0 && errno == EINTR);
    return (rc < 0) ? -errno : 0;
}

static int usbfs_disconnect_and_claim(void *vctx, int iface) {
    struct usbfs_ctx *ctx = (struct usbfs_ctx *)vctx;

    /* Detach any bound kernel driver (ignore ENODATA/EINVAL/ENOENT/ENOTTY). */
    struct usbdevfs_ioctl cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.ifno = iface;
    cmd.ioctl_code = (int)USBDEVFS_DISCONNECT;
    cmd.data = NULL;
    if (ioctl(ctx->fd, USBDEVFS_IOCTL, &cmd) < 0) {
        if (errno != ENODATA && errno != EINVAL && errno != ENOENT && errno != ENOTTY) {
            /* Best effort: proceed to claim and surface claim error if busy. */
        }
    }

    unsigned int ifno = (unsigned int)iface;
    int rc;
    do {
        rc = ioctl(ctx->fd, USBDEVFS_CLAIMINTERFACE, &ifno);
    } while (rc < 0 && errno == EINTR);
    return (rc < 0) ? -errno : 0;
}

static int usbfs_release_interface(void *vctx, int iface) {
    struct usbfs_ctx *ctx = (struct usbfs_ctx *)vctx;
    unsigned int ifno = (unsigned int)iface;
    int rc;
    do {
        rc = ioctl(ctx->fd, USBDEVFS_RELEASEINTERFACE, &ifno);
    } while (rc < 0 && errno == EINTR);
    return (rc < 0) ? -errno : 0;
}

static struct usb_transport make_usbfs_transport(struct usbfs_ctx *ctx) {
    struct usb_transport t;
    t.ctx = ctx;
    t.control_transfer = usbfs_control_transfer;
    t.bulk_transfer = usbfs_bulk_transfer;
    t.clear_halt = usbfs_clear_halt;
    t.disconnect_and_claim = usbfs_disconnect_and_claim;
    t.release_interface = usbfs_release_interface;
    return t;
}
#endif /* ORONIX_USB_SERIAL_TEST */

/* -------------------------------------------------------------------------
 * 5. RFC 2217 Telnet Com Port Control State Machine & Security Validation
 * ------------------------------------------------------------------------- */

enum rfc2217_parse_state {
    RFC_ST_DATA = 0,
    RFC_ST_IAC,
    RFC_ST_NEG,
    RFC_ST_SB,
    RFC_ST_SB_IAC
};

struct rfc2217_callbacks {
    void *ctx;
    int (*send_raw)(void *ctx, const uint8_t *buf, size_t len);
    int (*on_serial_tx)(void *ctx, const uint8_t *buf, size_t len);
    int (*on_line_cfg)(void *ctx, const struct serial_line_cfg *cfg);
    int (*on_modem_ctrl)(void *ctx, bool dtr, bool rts);
    int (*on_purge)(void *ctx, uint8_t mask);
};

struct rfc2217_session {
    enum rfc2217_parse_state state;
    uint8_t neg_cmd;
    uint8_t sb_buf[RFC2217_MAX_SB_LEN];
    size_t  sb_len;
    bool    sb_overflow;
    bool    sent_will_binary;
    bool    sent_do_binary;
    bool    sent_will_sga;
    bool    sent_do_sga;
    bool    sent_will_comport;
    bool    sent_do_comport;
    struct serial_line_cfg line;
    struct rfc2217_callbacks cb;
};

static bool rfc2217_is_loopback_host(const char *host) {
    if (!host || !*host) return false;
    if (strcasecmp(host, "localhost") == 0) return true;

    struct in_addr in4;
    if (inet_pton(AF_INET, host, &in4) == 1) {
        uint32_t addr = ntohl(in4.s_addr);
        return (addr & 0xFF000000U) == 0x7F000000U; /* 127.0.0.0/8 */
    }

    struct in6_addr in6;
    if (inet_pton(AF_INET6, host, &in6) == 1) {
        return IN6_IS_ADDR_LOOPBACK(&in6) != 0; /* ::1 */
    }

    return false;
}

static int rfc2217_parse_bind_spec(
        const char *spec,
        bool allow_non_loopback,
        bool allow_port_zero,
        char *host_out,
        size_t host_cap,
        uint16_t *port_out) {
    if (!spec || !*spec || !host_out || host_cap < 16U || !port_out) {
        return -EINVAL;
    }

    const char *port_str = NULL;
    if (spec[0] == '[') {
        const char *rb = strchr(spec, ']');
        if (!rb || rb[1] != ':' || rb[2] == '\0') return -EINVAL;
        size_t hlen = (size_t)(rb - (spec + 1));
        if (hlen == 0U || hlen >= host_cap) return -EINVAL;
        memcpy(host_out, spec + 1, hlen);
        host_out[hlen] = '\0';
        port_str = rb + 2;
    } else {
        const char *colon = strrchr(spec, ':');
        if (colon != NULL) {
            /* Bare IPv6 without brackets (more than one ':') is invalid. */
            if (strchr(spec, ':') != colon) return -EINVAL;
            size_t hlen = (size_t)(colon - spec);
            if (hlen == 0U || hlen >= host_cap) return -EINVAL;
            memcpy(host_out, spec, hlen);
            host_out[hlen] = '\0';
            port_str = colon + 1;
        } else {
            snprintf(host_out, host_cap, "127.0.0.1");
            port_str = spec;
        }
    }

    if (!port_str || !*port_str) return -EINVAL;
    unsigned long pval = 0;
    for (const char *p = port_str; *p != '\0'; p++) {
        if (*p < '0' || *p > '9') return -EINVAL;
        pval = pval * 10UL + (unsigned long)(*p - '0');
        if (pval > 65535UL) return -ERANGE;
    }
    if (pval == 0UL && !allow_port_zero) return -EINVAL;

    if (!allow_non_loopback && !rfc2217_is_loopback_host(host_out)) {
        return -EACCES;
    }

    *port_out = (uint16_t)pval;
    return 0;
}

static int rfc2217_send_sb_reply(
        struct rfc2217_session *s,
        uint8_t reply_cmd,
        const uint8_t *payload,
        size_t payload_len) {
    uint8_t frame[RFC2217_MAX_SB_LEN * 2U + 16U];
    if (payload_len > RFC2217_MAX_SB_LEN) return -EMSGSIZE;

    size_t pos = 0U;
    frame[pos++] = TELNET_IAC;
    frame[pos++] = TELNET_SB;
    frame[pos++] = TELNET_OPT_COM_PORT;
    frame[pos++] = reply_cmd;
    for (size_t i = 0; i < payload_len; i++) {
        if (payload[i] == TELNET_IAC) {
            frame[pos++] = TELNET_IAC;
        }
        frame[pos++] = payload[i];
    }
    frame[pos++] = TELNET_IAC;
    frame[pos++] = TELNET_SE;
    return s->cb.send_raw(s->cb.ctx, frame, pos);
}

static size_t rfc2217_escape_data(
        const uint8_t *in,
        size_t in_len,
        uint8_t *out,
        size_t out_cap) {
    size_t pos = 0U;
    for (size_t i = 0; i < in_len; i++) {
        if (in[i] == TELNET_IAC) {
            if (pos + 2U > out_cap) break;
            out[pos++] = TELNET_IAC;
            out[pos++] = TELNET_IAC;
        } else {
            if (pos + 1U > out_cap) break;
            out[pos++] = in[i];
        }
    }
    return pos;
}

static void rfc2217_init(
        struct rfc2217_session *s,
        const struct serial_line_cfg *initial_cfg,
        const struct rfc2217_callbacks *cb) {
    memset(s, 0, sizeof(*s));
    s->state = RFC_ST_DATA;
    s->line = *initial_cfg;
    s->cb = *cb;
}

static int rfc2217_send_greeting(struct rfc2217_session *s) {
    const uint8_t greeting[] = {
        TELNET_IAC, TELNET_WILL, TELNET_OPT_BINARY,
        TELNET_IAC, TELNET_DO,   TELNET_OPT_BINARY,
        TELNET_IAC, TELNET_WILL, TELNET_OPT_SGA,
        TELNET_IAC, TELNET_DO,   TELNET_OPT_SGA,
        TELNET_IAC, TELNET_WILL, TELNET_OPT_COM_PORT,
        TELNET_IAC, TELNET_DO,   TELNET_OPT_COM_PORT
    };
    s->sent_will_binary = true;
    s->sent_do_binary = true;
    s->sent_will_sga = true;
    s->sent_do_sga = true;
    s->sent_will_comport = true;
    s->sent_do_comport = true;
    return s->cb.send_raw(s->cb.ctx, greeting, sizeof(greeting));
}

static int rfc2217_handle_neg(struct rfc2217_session *s, uint8_t cmd, uint8_t opt) {
    uint8_t reply[3];
    reply[0] = TELNET_IAC;
    reply[2] = opt;

    if (cmd == TELNET_DO) {
        if (opt == TELNET_OPT_BINARY) {
            if (s->sent_will_binary) return 0;
            s->sent_will_binary = true;
            reply[1] = TELNET_WILL;
        } else if (opt == TELNET_OPT_SGA) {
            if (s->sent_will_sga) return 0;
            s->sent_will_sga = true;
            reply[1] = TELNET_WILL;
        } else if (opt == TELNET_OPT_COM_PORT) {
            if (s->sent_will_comport) return 0;
            s->sent_will_comport = true;
            reply[1] = TELNET_WILL;
        } else {
            reply[1] = TELNET_WONT;
        }
        return s->cb.send_raw(s->cb.ctx, reply, 3U);
    }

    if (cmd == TELNET_WILL) {
        if (opt == TELNET_OPT_BINARY) {
            if (s->sent_do_binary) return 0;
            s->sent_do_binary = true;
            reply[1] = TELNET_DO;
        } else if (opt == TELNET_OPT_SGA) {
            if (s->sent_do_sga) return 0;
            s->sent_do_sga = true;
            reply[1] = TELNET_DO;
        } else if (opt == TELNET_OPT_COM_PORT) {
            if (s->sent_do_comport) return 0;
            s->sent_do_comport = true;
            reply[1] = TELNET_DO;
        } else {
            reply[1] = TELNET_DONT;
        }
        return s->cb.send_raw(s->cb.ctx, reply, 3U);
    }

    return 0;
}

static int rfc2217_handle_subneg(struct rfc2217_session *s) {
    if (s->sb_overflow || s->sb_len < 2U || s->sb_buf[0] != TELNET_OPT_COM_PORT) {
        return 0;
    }

    uint8_t cmd = s->sb_buf[1];
    const uint8_t *args = &s->sb_buf[2];
    size_t arg_len = s->sb_len - 2U;

    switch (cmd) {
        case RFC2217_SIGNATURE: {
            const char *sig = "oronix-usb-serial";
            return rfc2217_send_sb_reply(s, RFC2217_SIGNATURE + RFC2217_SERVER_OFFSET,
                                         (const uint8_t *)sig, strlen(sig));
        }
        case RFC2217_SET_BAUDRATE: {
            if (arg_len != 4U) return 0;
            uint32_t baud = read_be32(args);
            if (baud != 0U) {
                struct serial_line_cfg next = s->line;
                next.baud = baud;
                if (s->cb.on_line_cfg && s->cb.on_line_cfg(s->cb.ctx, &next) == 0) {
                    s->line.baud = baud;
                }
            }
            uint8_t resp[4];
            write_be32(resp, s->line.baud);
            return rfc2217_send_sb_reply(s, RFC2217_SET_BAUDRATE + RFC2217_SERVER_OFFSET,
                                         resp, sizeof(resp));
        }
        case RFC2217_SET_DATASIZE: {
            if (arg_len != 1U) return 0;
            uint8_t db = args[0];
            if (db >= 5U && db <= 8U) {
                struct serial_line_cfg next = s->line;
                next.data_bits = db;
                if (s->cb.on_line_cfg && s->cb.on_line_cfg(s->cb.ctx, &next) == 0) {
                    s->line.data_bits = db;
                }
            }
            uint8_t resp = s->line.data_bits;
            return rfc2217_send_sb_reply(s, RFC2217_SET_DATASIZE + RFC2217_SERVER_OFFSET,
                                         &resp, 1U);
        }
        case RFC2217_SET_PARITY: {
            if (arg_len != 1U) return 0;
            uint8_t p = args[0];
            if (p >= 1U && p <= 5U) {
                struct serial_line_cfg next = s->line;
                next.parity = (uint8_t)(p - 1U); /* RFC2217 1..5 -> internal 0..4 */
                if (s->cb.on_line_cfg && s->cb.on_line_cfg(s->cb.ctx, &next) == 0) {
                    s->line.parity = next.parity;
                }
            }
            uint8_t resp = (uint8_t)(s->line.parity + 1U);
            return rfc2217_send_sb_reply(s, RFC2217_SET_PARITY + RFC2217_SERVER_OFFSET,
                                         &resp, 1U);
        }
        case RFC2217_SET_STOPSIZE: {
            if (arg_len != 1U) return 0;
            uint8_t st = args[0];
            if (st >= 1U && st <= 3U) {
                struct serial_line_cfg next = s->line;
                next.stop_bits = st;
                if (s->cb.on_line_cfg && s->cb.on_line_cfg(s->cb.ctx, &next) == 0) {
                    s->line.stop_bits = st;
                }
            }
            uint8_t resp = s->line.stop_bits;
            return rfc2217_send_sb_reply(s, RFC2217_SET_STOPSIZE + RFC2217_SERVER_OFFSET,
                                         &resp, 1U);
        }
        case RFC2217_SET_CONTROL: {
            if (arg_len != 1U) return 0;
            uint8_t c = args[0];
            uint8_t resp = 1U;
            switch (c) {
                case 0:
                case 1:
                case 2:
                case 3:
                    resp = 1U; /* No outbound flow control */
                    break;
                case 4:
                case 6:
                    resp = 6U; /* BREAK OFF */
                    break;
                case 5:
                    resp = 5U; /* BREAK ON ack */
                    break;
                case 7:
                    resp = s->line.dtr ? 8U : 9U;
                    break;
                case 8: /* DTR ON */
                    if (!s->cb.on_modem_ctrl ||
                        s->cb.on_modem_ctrl(s->cb.ctx, true, s->line.rts) == 0) {
                        s->line.dtr = true;
                    }
                    resp = s->line.dtr ? 8U : 9U;
                    break;
                case 9: /* DTR OFF */
                    if (!s->cb.on_modem_ctrl ||
                        s->cb.on_modem_ctrl(s->cb.ctx, false, s->line.rts) == 0) {
                        s->line.dtr = false;
                    }
                    resp = s->line.dtr ? 8U : 9U;
                    break;
                case 10:
                    resp = s->line.rts ? 11U : 12U;
                    break;
                case 11: /* RTS ON */
                    if (!s->cb.on_modem_ctrl ||
                        s->cb.on_modem_ctrl(s->cb.ctx, s->line.dtr, true) == 0) {
                        s->line.rts = true;
                    }
                    resp = s->line.rts ? 11U : 12U;
                    break;
                case 12: /* RTS OFF */
                    if (!s->cb.on_modem_ctrl ||
                        s->cb.on_modem_ctrl(s->cb.ctx, s->line.dtr, false) == 0) {
                        s->line.rts = false;
                    }
                    resp = s->line.rts ? 11U : 12U;
                    break;
                default:
                    resp = 14U; /* No inbound flow control */
                    break;
            }
            return rfc2217_send_sb_reply(s, RFC2217_SET_CONTROL + RFC2217_SERVER_OFFSET,
                                         &resp, 1U);
        }
        case RFC2217_SET_LINESTATE: {
            uint8_t m = (arg_len >= 1U) ? args[0] : 0U;
            return rfc2217_send_sb_reply(s, RFC2217_SET_LINESTATE + RFC2217_SERVER_OFFSET,
                                         &m, 1U);
        }
        case RFC2217_SET_MODEMSTATE: {
            uint8_t m = (arg_len >= 1U) ? args[0] : 0U;
            return rfc2217_send_sb_reply(s, RFC2217_SET_MODEMSTATE + RFC2217_SERVER_OFFSET,
                                         &m, 1U);
        }
        case RFC2217_PURGE_DATA: {
            if (arg_len != 1U) return 0;
            uint8_t m = args[0];
            if (m >= 1U && m <= 3U && s->cb.on_purge) {
                (void)s->cb.on_purge(s->cb.ctx, m);
            }
            return rfc2217_send_sb_reply(s, RFC2217_PURGE_DATA + RFC2217_SERVER_OFFSET,
                                         &m, 1U);
        }
        default:
            return 0;
    }
}

static int rfc2217_feed_input(struct rfc2217_session *s, const uint8_t *buf, size_t len) {
    uint8_t tx_buf[1024];
    size_t tx_pos = 0U;

    for (size_t i = 0; i < len; i++) {
        uint8_t b = buf[i];
        switch (s->state) {
            case RFC_ST_DATA:
                if (b == TELNET_IAC) {
                    if (tx_pos > 0U && s->cb.on_serial_tx) {
                        int rc = s->cb.on_serial_tx(s->cb.ctx, tx_buf, tx_pos);
                        tx_pos = 0U;
                        if (rc < 0) return rc;
                    }
                    s->state = RFC_ST_IAC;
                } else {
                    tx_buf[tx_pos++] = b;
                    if (tx_pos == sizeof(tx_buf)) {
                        int rc = s->cb.on_serial_tx ? s->cb.on_serial_tx(s->cb.ctx, tx_buf, tx_pos) : 0;
                        tx_pos = 0U;
                        if (rc < 0) return rc;
                    }
                }
                break;

            case RFC_ST_IAC:
                if (b == TELNET_IAC) {
                    tx_buf[tx_pos++] = TELNET_IAC;
                    if (tx_pos == sizeof(tx_buf)) {
                        int rc = s->cb.on_serial_tx ? s->cb.on_serial_tx(s->cb.ctx, tx_buf, tx_pos) : 0;
                        tx_pos = 0U;
                        if (rc < 0) return rc;
                    }
                    s->state = RFC_ST_DATA;
                } else if (b == TELNET_WILL || b == TELNET_WONT ||
                           b == TELNET_DO   || b == TELNET_DONT) {
                    s->neg_cmd = b;
                    s->state = RFC_ST_NEG;
                } else if (b == TELNET_SB) {
                    s->sb_len = 0U;
                    s->sb_overflow = false;
                    s->state = RFC_ST_SB;
                } else {
                    s->state = RFC_ST_DATA;
                }
                break;

            case RFC_ST_NEG: {
                int rc = rfc2217_handle_neg(s, s->neg_cmd, b);
                s->state = RFC_ST_DATA;
                if (rc < 0) return rc;
                break;
            }

            case RFC_ST_SB:
                if (b == TELNET_IAC) {
                    s->state = RFC_ST_SB_IAC;
                } else if (s->sb_len < RFC2217_MAX_SB_LEN) {
                    s->sb_buf[s->sb_len++] = b;
                } else {
                    s->sb_overflow = true;
                }
                break;

            case RFC_ST_SB_IAC:
                if (b == TELNET_IAC) {
                    if (s->sb_len < RFC2217_MAX_SB_LEN) {
                        s->sb_buf[s->sb_len++] = TELNET_IAC;
                    } else {
                        s->sb_overflow = true;
                    }
                    s->state = RFC_ST_SB;
                } else if (b == TELNET_SE) {
                    int rc = rfc2217_handle_subneg(s);
                    s->sb_len = 0U;
                    s->sb_overflow = false;
                    s->state = RFC_ST_DATA;
                    if (rc < 0) return rc;
                } else {
                    s->sb_len = 0U;
                    s->sb_overflow = false;
                    s->state = RFC_ST_DATA;
                }
                break;
        }
    }

    if (tx_pos > 0U && s->cb.on_serial_tx) {
        return s->cb.on_serial_tx(s->cb.ctx, tx_buf, tx_pos);
    }
    return 0;
}

/* -------------------------------------------------------------------------
 * 6. Live RFC 2217 TCP Server Runner
 * ------------------------------------------------------------------------- */

static int send_all_fd(int fd, const uint8_t *buf, size_t len) {
    size_t pos = 0U;
    while (pos < len) {
        ssize_t n;
        do {
            n = send(fd, buf + pos, len - pos, MSG_NOSIGNAL);
        } while (n < 0 && errno == EINTR);
        if (n <= 0) return (n < 0) ? -errno : -EPIPE;
        pos += (size_t)n;
    }
    return 0;
}

static bool is_usb_fatal_err(int err) {
    return err == -ENODEV || err == -ESHUTDOWN || err == -ECONNRESET ||
           err == -ENOENT || err == -EBADF;
}

struct rfc2217_client_bridge {
    struct usb_serial_handle *serial;
    int client_fd;
    pthread_mutex_t write_mu;
    volatile int stop_client;
    volatile int usb_fatal;
};

static int rfc2217_bridge_send_raw(void *vctx, const uint8_t *buf, size_t len) {
    struct rfc2217_client_bridge *b = (struct rfc2217_client_bridge *)vctx;
    pthread_mutex_lock(&b->write_mu);
    int rc = send_all_fd(b->client_fd, buf, len);
    pthread_mutex_unlock(&b->write_mu);
    return rc;
}

static int rfc2217_bridge_serial_tx(void *vctx, const uint8_t *buf, size_t len) {
    struct rfc2217_client_bridge *b = (struct rfc2217_client_bridge *)vctx;
    int rc = serial_write_all(b->serial, buf, len);
    if (is_usb_fatal_err(rc)) {
        b->usb_fatal = 1;
    }
    return rc;
}

static int rfc2217_bridge_line_cfg(void *vctx, const struct serial_line_cfg *cfg) {
    struct rfc2217_client_bridge *b = (struct rfc2217_client_bridge *)vctx;
    int rc = serial_set_line_coding(b->serial, cfg);
    if (is_usb_fatal_err(rc)) b->usb_fatal = 1;
    return rc;
}

static int rfc2217_bridge_modem_ctrl(void *vctx, bool dtr, bool rts) {
    struct rfc2217_client_bridge *b = (struct rfc2217_client_bridge *)vctx;
    int rc = serial_set_modem_ctrl(b->serial, dtr, rts);
    if (is_usb_fatal_err(rc)) b->usb_fatal = 1;
    return rc;
}

static int rfc2217_bridge_purge(void *vctx, uint8_t mask) {
    struct rfc2217_client_bridge *b = (struct rfc2217_client_bridge *)vctx;
    int rc = serial_purge(b->serial, mask);
    if (is_usb_fatal_err(rc)) b->usb_fatal = 1;
    return rc;
}

static void *rfc2217_usb_rx_thread(void *arg) {
    struct rfc2217_client_bridge *b = (struct rfc2217_client_bridge *)arg;
    uint8_t rx_buf[USB_BULK_BUF_SIZE];
    uint8_t esc_buf[USB_BULK_BUF_SIZE * 2U];

    while (!b->stop_client && !g_stop_signal) {
        int n = serial_read_chunk(b->serial, rx_buf, sizeof(rx_buf), USB_BULK_IN_TIMEOUT_MS);
        if (n > 0) {
            size_t esc_len = rfc2217_escape_data(rx_buf, (size_t)n, esc_buf, sizeof(esc_buf));
            if (esc_len > 0U) {
                if (rfc2217_bridge_send_raw(b, esc_buf, esc_len) < 0) {
                    b->stop_client = 1;
                    break;
                }
            }
        } else if (n < 0) {
            if (n == -ETIMEDOUT || n == -EAGAIN || n == -EINTR) {
                continue;
            }
            if (is_usb_fatal_err(n)) {
                b->usb_fatal = 1;
                b->stop_client = 1;
                break;
            }
            sleep_ms(10U);
        }
    }
    return NULL;
}

static bool sockaddr_is_loopback(const struct sockaddr *sa) {
    if (!sa) return false;
    if (sa->sa_family == AF_INET) {
        const struct sockaddr_in *s4 = (const struct sockaddr_in *)sa;
        return (ntohl(s4->sin_addr.s_addr) & 0xFF000000U) == 0x7F000000U;
    }
    if (sa->sa_family == AF_INET6) {
        const struct sockaddr_in6 *s6 = (const struct sockaddr_in6 *)sa;
        return IN6_IS_ADDR_LOOPBACK(&s6->sin6_addr) != 0;
    }
    return false;
}

static int rfc2217_listen_socket(
        const char *host,
        uint16_t port,
        bool require_loopback,
        uint16_t *bound_port_out) {
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;

    char port_s[16];
    snprintf(port_s, sizeof(port_s), "%u", (unsigned)port);

    struct addrinfo *res = NULL;
    int gai = getaddrinfo(host, port_s, &hints, &res);
    if (gai != 0 || !res) {
        return -EINVAL;
    }

    int lfd = -1;
    int last_err = EADDRNOTAVAIL;
    for (struct addrinfo *ai = res; ai != NULL; ai = ai->ai_next) {
        if (require_loopback && !sockaddr_is_loopback(ai->ai_addr)) {
            last_err = EACCES;
            continue;
        }
        int fd = socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC, ai->ai_protocol);
        if (fd < 0) {
            last_err = errno;
            continue;
        }
        int one = 1;
        (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        if (bind(fd, ai->ai_addr, ai->ai_addrlen) == 0 && listen(fd, 4) == 0) {
            lfd = fd;
            if (bound_port_out) {
                struct sockaddr_storage ss;
                socklen_t sslen = sizeof(ss);
                if (getsockname(fd, (struct sockaddr *)&ss, &sslen) == 0) {
                    if (ss.ss_family == AF_INET) {
                        *bound_port_out = ntohs(((struct sockaddr_in *)&ss)->sin_port);
                    } else if (ss.ss_family == AF_INET6) {
                        *bound_port_out = ntohs(((struct sockaddr_in6 *)&ss)->sin6_port);
                    }
                }
            }
            break;
        }
        last_err = errno;
        close(fd);
    }

    freeaddrinfo(res);
    return (lfd >= 0) ? lfd : -last_err;
}

static int run_rfc2217_server(
        struct usb_serial_handle *serial,
        int listen_fd,
        volatile int *ext_stop,
        bool accept_once) {
    int usb_fatal = 0;

    while (!g_stop_signal && !(ext_stop && *ext_stop) && !usb_fatal) {
        struct pollfd pfd;
        pfd.fd = listen_fd;
        pfd.events = POLLIN;
        pfd.revents = 0;

        int prc = poll(&pfd, 1, 100);
        if (prc < 0) {
            if (errno == EINTR) continue;
            return -errno;
        }
        if (prc == 0) continue;

        int cfd = accept(listen_fd, NULL, NULL);
        if (cfd < 0) {
            if (errno == EINTR || errno == EAGAIN) continue;
            return -errno;
        }
        int cfl = fcntl(cfd, F_GETFD);
        if (cfl >= 0) (void)fcntl(cfd, F_SETFD, cfl | FD_CLOEXEC);
        int one = 1;
        (void)setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

        struct rfc2217_client_bridge bridge;
        memset(&bridge, 0, sizeof(bridge));
        bridge.serial = serial;
        bridge.client_fd = cfd;
        pthread_mutex_init(&bridge.write_mu, NULL);

        struct rfc2217_callbacks cbs;
        cbs.ctx = &bridge;
        cbs.send_raw = rfc2217_bridge_send_raw;
        cbs.on_serial_tx = rfc2217_bridge_serial_tx;
        cbs.on_line_cfg = rfc2217_bridge_line_cfg;
        cbs.on_modem_ctrl = rfc2217_bridge_modem_ctrl;
        cbs.on_purge = rfc2217_bridge_purge;

        struct serial_line_cfg initial_line = serial_get_line_cfg(serial);
        struct rfc2217_session sess;
        rfc2217_init(&sess, &initial_line, &cbs);
        (void)rfc2217_send_greeting(&sess);

        pthread_t rx_th;
        int th_rc = pthread_create(&rx_th, NULL, rfc2217_usb_rx_thread, &bridge);
        if (th_rc != 0) {
            shutdown(cfd, SHUT_RDWR);
            close(cfd);
            pthread_mutex_destroy(&bridge.write_mu);
            if (accept_once) return -th_rc;
            continue;
        }

        uint8_t in_buf[2048];
        while (!bridge.stop_client && !g_stop_signal && !(ext_stop && *ext_stop)) {
            struct pollfd cpfd;
            cpfd.fd = cfd;
            cpfd.events = POLLIN;
            cpfd.revents = 0;

            int crc = poll(&cpfd, 1, 50);
            if (crc < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (crc == 0) continue;
            if (cpfd.revents & (POLLERR | POLLNVAL)) break;
            if (cpfd.revents & POLLIN) {
                ssize_t n;
                do {
                    n = recv(cfd, in_buf, sizeof(in_buf), 0);
                } while (n < 0 && errno == EINTR);
                if (n <= 0) break;
                if (rfc2217_feed_input(&sess, in_buf, (size_t)n) < 0) {
                    break;
                }
            } else if (cpfd.revents & POLLHUP) {
                break;
            }
        }

        bridge.stop_client = 1;
        shutdown(cfd, SHUT_RDWR);
        pthread_join(rx_th, NULL);
        close(cfd);
        pthread_mutex_destroy(&bridge.write_mu);

        usb_fatal = bridge.usb_fatal;
        if (accept_once) break;
    }

    return usb_fatal ? -ENODEV : 0;
}

/* -------------------------------------------------------------------------
 * 7. Linux PTY Output Mode Runner
 * ------------------------------------------------------------------------- */

static uint32_t termios_speed_to_baud(speed_t sp) {
    switch (sp) {
        case B300:    return 300U;
        case B1200:   return 1200U;
        case B2400:   return 2400U;
        case B4800:   return 4800U;
        case B9600:   return 9600U;
        case B19200:  return 19200U;
        case B38400:  return 38400U;
        case B57600:  return 57600U;
        case B115200: return 115200U;
        case B230400: return 230400U;
#ifdef B460800
        case B460800: return 460800U;
#endif
#ifdef B500000
        case B500000: return 500000U;
#endif
#ifdef B576000
        case B576000: return 576000U;
#endif
#ifdef B921600
        case B921600: return 921600U;
#endif
#ifdef B1000000
        case B1000000: return 1000000U;
#endif
#ifdef B1500000
        case B1500000: return 1500000U;
#endif
#ifdef B2000000
        case B2000000: return 2000000U;
#endif
        default:      return 0U;
    }
}

static speed_t baud_to_termios_speed(uint32_t baud) {
    switch (baud) {
        case 300U:     return B300;
        case 1200U:    return B1200;
        case 2400U:    return B2400;
        case 4800U:    return B4800;
        case 9600U:    return B9600;
        case 19200U:   return B19200;
        case 38400U:   return B38400;
        case 57600U:   return B57600;
        case 115200U:  return B115200;
        case 230400U:  return B230400;
#ifdef B460800
        case 460800U:  return B460800;
#endif
#ifdef B500000
        case 500000U:  return B500000;
#endif
#ifdef B576000
        case 576000U:  return B576000;
#endif
#ifdef B921600
        case 921600U:  return B921600;
#endif
#ifdef B1000000
        case 1000000U: return B1000000;
#endif
#ifdef B1500000
        case 1500000U: return B1500000;
#endif
#ifdef B2000000
        case 2000000U: return B2000000;
#endif
        default:       return B0;
    }
}

static int pty_open_raw(
        int *master_fd_out,
        char *slave_name_out,
        size_t slave_name_cap,
        uint32_t initial_baud,
        uint32_t *initial_pty_baud_out) {
    int mfd = posix_openpt(O_RDWR | O_NOCTTY);
    if (mfd < 0) return -errno;
    int fl = fcntl(mfd, F_GETFD);
    if (fl >= 0) (void)fcntl(mfd, F_SETFD, fl | FD_CLOEXEC);

    if (grantpt(mfd) != 0 || unlockpt(mfd) != 0) {
        int err = errno;
        close(mfd);
        return -err;
    }

    const char *sname = ptsname(mfd);
    if (!sname || strlen(sname) >= slave_name_cap) {
        close(mfd);
        return -EINVAL;
    }
    snprintf(slave_name_out, slave_name_cap, "%s", sname);

    uint32_t pty_baud = 0U;
    /* Configure raw mode & initial speed on slave so pts line discipline starts raw. */
    int sfd = open(sname, O_RDWR | O_NOCTTY | O_CLOEXEC);
    int cfg_fd = (sfd >= 0) ? sfd : mfd;
    struct termios tio;
    if (tcgetattr(cfg_fd, &tio) == 0) {
        tio.c_iflag &= ~(tcflag_t)(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON);
        tio.c_oflag &= ~(tcflag_t)OPOST;
        tio.c_lflag &= ~(tcflag_t)(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
        tio.c_cflag &= ~(tcflag_t)(CSIZE | PARENB);
        tio.c_cflag |= CS8;
        tio.c_cc[VMIN] = 1;
        tio.c_cc[VTIME] = 0;
        speed_t sp = baud_to_termios_speed(initial_baud);
        if (sp != B0) {
            cfsetispeed(&tio, sp);
            cfsetospeed(&tio, sp);
        }
        (void)tcsetattr(cfg_fd, TCSANOW, &tio);
        if (tcgetattr(cfg_fd, &tio) == 0) {
            pty_baud = termios_speed_to_baud(cfgetospeed(&tio));
        }
    }
    if (sfd >= 0) close(sfd);

    if (initial_pty_baud_out) *initial_pty_baud_out = pty_baud;
    *master_fd_out = mfd;
    return 0;
}

static int pty_create_symlink(const char *slave_name, const char *symlink_path) {
    if (!slave_name || !*slave_name || !symlink_path || !*symlink_path) {
        return -EINVAL;
    }
    if (symlink(slave_name, symlink_path) == 0) {
        return 0;
    }
    if (errno != EEXIST) {
        return -errno;
    }
    struct stat st;
    if (lstat(symlink_path, &st) != 0) {
        return -errno;
    }
    if (!S_ISLNK(st.st_mode)) {
        return -EEXIST;
    }
    if (unlink(symlink_path) != 0) {
        return -errno;
    }
    if (symlink(slave_name, symlink_path) != 0) {
        return -errno;
    }
    return 0;
}

/* Remove symlink_path ONLY if it is still a symlink pointing to expected_target. */
static void pty_remove_owned_symlink(const char *symlink_path, const char *expected_target) {
    if (!symlink_path || !expected_target) return;
    struct stat st;
    if (lstat(symlink_path, &st) != 0 || !S_ISLNK(st.st_mode)) {
        return;
    }
    char target[PATH_MAX];
    ssize_t n = readlink(symlink_path, target, sizeof(target) - 1U);
    if (n <= 0) return;
    target[n] = '\0';
    if (strcmp(target, expected_target) == 0) {
        (void)unlink(symlink_path);
    }
}

/*
 * Decide whether the token immediately after `--pty` looks like a USB device
 * argument rather than a PTY symlink path. Uses lstat() (never stat()) so a
 * stale symlink pointing to /dev/pts/N is NOT misclassified as a char device.
 */
static bool pty_arg_looks_like_device(const char *nxt, const char *env_fd_str) {
    if (!nxt || !*nxt) return true;
    if (nxt[0] == '-') return true;
    if (strncmp(nxt, "/dev/bus/usb/", 13) == 0) return true;
    if (env_fd_str && env_fd_str[0] != '\0' && strcmp(nxt, env_fd_str) == 0) return true;
    struct stat st;
    if (lstat(nxt, &st) == 0 && S_ISCHR(st.st_mode)) return true;
    return false;
}

struct pty_bridge_ctx {
    struct usb_serial_handle *serial;
    int master_fd;
    volatile int *ext_stop;
    volatile int stop_flag;
    volatile int usb_fatal;
};

static int write_all_pty(int fd, const uint8_t *buf, size_t len,
                         volatile int *stop_flag, volatile int *ext_stop) {
    size_t pos = 0U;
    while (pos < len && !g_stop_signal && !(*stop_flag) && !(ext_stop && *ext_stop)) {
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLOUT;
        pfd.revents = 0;
        int prc = poll(&pfd, 1, 50);
        if (prc < 0) {
            if (errno == EINTR) continue;
            return -errno;
        }
        if (prc == 0) continue;
        if (pfd.revents & (POLLERR | POLLNVAL)) return -EIO;
        if (pfd.revents & POLLOUT) {
            ssize_t n = write(fd, buf + pos, len - pos);
            if (n < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EIO) {
                    sleep_ms(10U);
                    continue;
                }
                return -errno;
            }
            pos += (size_t)n;
        }
    }
    return 0;
}

static void *pty_usb_rx_thread(void *arg) {
    struct pty_bridge_ctx *ctx = (struct pty_bridge_ctx *)arg;
    uint8_t buf[USB_BULK_BUF_SIZE];

    while (!ctx->stop_flag && !g_stop_signal && !(ctx->ext_stop && *ctx->ext_stop)) {
        int n = serial_read_chunk(ctx->serial, buf, sizeof(buf), USB_BULK_IN_TIMEOUT_MS);
        if (n > 0) {
            if (write_all_pty(ctx->master_fd, buf, (size_t)n, &ctx->stop_flag, ctx->ext_stop) < 0) {
                break;
            }
        } else if (n < 0) {
            if (n == -ETIMEDOUT || n == -EAGAIN || n == -EINTR) continue;
            if (is_usb_fatal_err(n)) {
                ctx->usb_fatal = 1;
                ctx->stop_flag = 1;
                break;
            }
            sleep_ms(10U);
        }
    }
    return NULL;
}

static int run_pty_bridge(
        struct usb_serial_handle *serial,
        int master_fd,
        uint32_t initial_pty_baud,
        volatile int *ext_stop) {
    struct pty_bridge_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.serial = serial;
    ctx.master_fd = master_fd;
    ctx.ext_stop = ext_stop;

    uint32_t last_pty_baud = initial_pty_baud;
    if (last_pty_baud == 0U) {
        struct termios init_tio;
        if (tcgetattr(master_fd, &init_tio) == 0) {
            last_pty_baud = termios_speed_to_baud(cfgetospeed(&init_tio));
        }
    }

    pthread_t rx_th;
    int th_rc = pthread_create(&rx_th, NULL, pty_usb_rx_thread, &ctx);
    if (th_rc != 0) {
        return -th_rc;
    }

    uint8_t tx_buf[2048];
    while (!ctx.stop_flag && !g_stop_signal && !(ext_stop && *ext_stop)) {
        struct pollfd pfd;
        pfd.fd = master_fd;
        pfd.events = POLLIN;
        pfd.revents = 0;

        int prc = poll(&pfd, 1, 50);
        if (prc < 0) {
            if (errno == EINTR) continue;
            break;
        }

        /* Propagate slave baudrate changes (e.g., stty / minicom) to USB chip. */
        struct termios cur_tio;
        if (tcgetattr(master_fd, &cur_tio) == 0) {
            uint32_t cur_baud = termios_speed_to_baud(cfgetospeed(&cur_tio));
            if (cur_baud != 0U && cur_baud != last_pty_baud) {
                last_pty_baud = cur_baud;
                (void)serial_set_baud(serial, cur_baud);
            }
        }

        if (prc == 0) continue;

        if (pfd.revents & POLLIN) {
            ssize_t n = read(master_fd, tx_buf, sizeof(tx_buf));
            if (n > 0) {
                int rc = serial_write_all(serial, tx_buf, (size_t)n);
                if (is_usb_fatal_err(rc)) {
                    ctx.usb_fatal = 1;
                    break;
                }
            } else if (n < 0 && errno != EINTR && errno != EAGAIN) {
                /* EIO happens transiently when last PTY slave closes. */
                sleep_ms(20U);
            }
        } else if (pfd.revents & POLLHUP) {
            /* No slave currently open: wait cleanly without busy-looping. */
            sleep_ms(20U);
        }
    }

    ctx.stop_flag = 1;
    pthread_join(rx_th, NULL);
    return ctx.usb_fatal ? -ENODEV : 0;
}

static bool is_all_digits(const char *s) {
    if (!s || !*s) return false;
    for (const char *p = s; *p != '\0'; p++) {
        if (*p < '0' || *p > '9') return false;
    }
    return true;
}

static bool parse_nonneg_int(const char *s, int *out) {
    if (!is_all_digits(s)) return false;
    errno = 0;
    char *end = NULL;
    long v = strtol(s, &end, 10);
    if (errno != 0 || !end || *end != '\0' || v < 0 || v > INT_MAX) return false;
    *out = (int)v;
    return true;
}

static bool parse_u32_range(const char *s, uint32_t min_v, uint32_t max_v, uint32_t *out) {
    if (!is_all_digits(s)) return false;
    errno = 0;
    char *end = NULL;
    unsigned long v = strtoul(s, &end, 10);
    if (errno != 0 || !end || *end != '\0' || v < min_v || v > max_v) return false;
    *out = (uint32_t)v;
    return true;
}

/* -------------------------------------------------------------------------
 * 8. Virtual TTY Daemon (--vtty-daemon) - Single-Threaded Async URB Engine
 * ------------------------------------------------------------------------- */

#if !defined(ORONIX_USB_SERIAL_TEST) || defined(ORONIX_VTTY_DAEMON_TEST)

#ifndef FIONREAD
#define FIONREAD 0x541B
#endif

/* Linux LP64 termios/termios2 bit constants (identical on aarch64 & x86_64). */
#define VTTY_CSIZE          0000060U
#define VTTY_CS5            0000000U
#define VTTY_CS6            0000020U
#define VTTY_CS7            0000040U
#define VTTY_CS8            0000060U
#define VTTY_CSTOPB         0000100U
#define VTTY_CREAD          0000200U
#define VTTY_PARENB         0000400U
#define VTTY_PARODD         0001000U
#define VTTY_HUPCL          0002000U
#define VTTY_CLOCAL         0004000U
#define VTTY_CMSPAR         010000000000U
#define VTTY_B115200        0010002U
#define VTTY_VTIME_IDX      5U
#define VTTY_VMIN_IDX       6U

#define VTTY_TOTAL_SLOTS         (VTTY_MAX_PORTS * 2U)
#define VTTY_MAX_CLIENTS_PORT    16U
#define VTTY_MAX_CTL_CONNS       64U
#define VTTY_NUM_RX_URBS         2U
#define VTTY_NUM_TX_URBS         2U
#define VTTY_TX_RING_CAP         65536U
#define VTTY_CLIENT_RX_RING_CAP  65536U
#define VTTY_DEFAULT_GRACE_MS    10000ULL
#define VTTY_DEFAULT_RESCAN_MS   200ULL
#define VTTY_UEVENT_RESCAN_MS    1000ULL
#define VTTY_UEVENT_RETRY_MS     1000ULL
#define VTTY_BREAK_DURATION_MS   250ULL

struct vtty_probed_port {
    uint8_t kind; /* VTTY_KIND_ACM or VTTY_KIND_USB */
    struct usb_serial_device_cfg cfg;
};

struct vtty_usb_backend {
    void *ctx;
    int (*open_dev)(void *ctx, uint16_t bus, uint16_t dev,
                    const struct usb_serial_device_cfg *cfg,
                    void **out_dev_ctx, int *out_poll_fd, short *out_poll_events);
    void (*close_dev)(void *ctx, void *dev_ctx);
    void (*fill_transport)(void *ctx, void *dev_ctx, struct usb_transport *t);
    int (*submit_rx)(void *ctx, void *dev_ctx, uint8_t ep, uint8_t *buf, size_t len, void *tag);
    int (*submit_tx)(void *ctx, void *dev_ctx, uint8_t ep, const uint8_t *buf, size_t len, void *tag);
    int (*discard_all)(void *ctx, void *dev_ctx);
    int (*reap_urb)(void *ctx, void *dev_ctx, void **out_tag, int *out_status, size_t *out_actual_len);
    int (*get_modem_status)(void *ctx, void *dev_ctx, uint32_t *bits_out);
};

struct vtty_daemon_opts {
    const char *vtty_dir;
    const char *usb_sock_path;      /* NULL or "" disables usb.sock subscription */
    const char *sys_usb_dir;        /* default "/sys/bus/usb/devices" */
    const char *sys_usb_link_base;  /* default "/sys/devices/virtual/usb" */
    uint64_t    grace_ms;           /* 0 => VTTY_DEFAULT_GRACE_MS (10s) */
    uint64_t    rescan_ms;          /* 0 => VTTY_DEFAULT_RESCAN_MS (200ms) */
    const struct vtty_usb_backend *backend; /* NULL => real Linux usbfs backend */
    volatile int *ext_stop;         /* optional external stop flag for tests */
    volatile int *ready_flag;       /* optional flag set to 1 once sockets + initial scan ready */
};

static uint64_t vtty_now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0ULL;
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static int serial_set_break_locked(struct usb_serial_handle *h, bool on) {
    struct usb_transport *t = &h->transport;
    uint16_t ctrl_if = (uint16_t)h->dev.ctrl_iface;
    int rc = 0;
    switch (h->dev.driver) {
        case DRV_CDC:
        case DRV_PL2303:
            rc = t->control_transfer(t->ctx, 0x21U, 0x23U,
                                     on ? 0xFFFFU : 0x0000U, ctrl_if,
                                     NULL, 0U, USB_CTRL_TIMEOUT_MS);
            break;
        case DRV_CP210X:
            rc = t->control_transfer(t->ctx, 0x41U, 0x05U,
                                     on ? 0x0001U : 0x0000U, ctrl_if,
                                     NULL, 0U, USB_CTRL_TIMEOUT_MS);
            break;
        case DRV_FTDI: {
            uint16_t ch = (uint16_t)(h->dev.ctrl_iface + 1);
            uint16_t val = ftdi_encode_data(&h->line) | (on ? 0x4000U : 0x0000U);
            rc = t->control_transfer(t->ctx, 0x40U, 0x04U, val, ch,
                                     NULL, 0U, USB_CTRL_TIMEOUT_MS);
            break;
        }
        case DRV_CH340: {
            uint16_t widx = on ? 0xBFEEU : 0xFFFFU;
            rc = t->control_transfer(t->ctx, 0x40U, 0x9AU, 0x1805U, widx,
                                     NULL, 0U, USB_CTRL_TIMEOUT_MS);
            break;
        }
        default:
            return -EINVAL;
    }
    return (rc < 0) ? rc : 0;
}

static int serial_set_break(struct usb_serial_handle *h, bool on) {
    pthread_mutex_lock(&h->io_mu);
    int rc = serial_set_break_locked(h, on);
    pthread_mutex_unlock(&h->io_mu);
    return rc;
}

static uint32_t vtty_cbaud_to_rate(uint32_t cbaud) {
    switch (cbaud) {
        case 0000000U: return 0U;
        case 0000001U: return 50U;
        case 0000002U: return 75U;
        case 0000003U: return 110U;
        case 0000004U: return 134U;
        case 0000005U: return 150U;
        case 0000006U: return 200U;
        case 0000007U: return 300U;
        case 0000010U: return 600U;
        case 0000011U: return 1200U;
        case 0000012U: return 1800U;
        case 0000013U: return 2400U;
        case 0000014U: return 4800U;
        case 0000015U: return 9600U;
        case 0000016U: return 19200U;
        case 0000017U: return 38400U;
        case 0010001U: return 57600U;
        case 0010002U: return 115200U;
        case 0010003U: return 230400U;
        case 0010004U: return 460800U;
        case 0010005U: return 500000U;
        case 0010006U: return 576000U;
        case 0010007U: return 921600U;
        case 0010010U: return 1000000U;
        case 0010011U: return 1152000U;
        case 0010012U: return 1500000U;
        case 0010013U: return 2000000U;
        case 0010014U: return 2500000U;
        case 0010015U: return 3000000U;
        case 0010016U: return 3500000U;
        case 0010017U: return 4000000U;
        default:       return 0U;
    }
}

static uint32_t vtty_rate_to_cbaud(uint32_t rate) {
    switch (rate) {
        case 0U:       return 0000000U;
        case 50U:      return 0000001U;
        case 75U:      return 0000002U;
        case 110U:     return 0000003U;
        case 134U:     return 0000004U;
        case 150U:     return 0000005U;
        case 200U:     return 0000006U;
        case 300U:     return 0000007U;
        case 600U:     return 0000010U;
        case 1200U:    return 0000011U;
        case 1800U:    return 0000012U;
        case 2400U:    return 0000013U;
        case 4800U:    return 0000014U;
        case 9600U:    return 0000015U;
        case 19200U:   return 0000016U;
        case 38400U:   return 0000017U;
        case 57600U:   return 0010001U;
        case 115200U:  return 0010002U;
        case 230400U:  return 0010003U;
        case 460800U:  return 0010004U;
        case 500000U:  return 0010005U;
        case 576000U:  return 0010006U;
        case 921600U:  return 0010007U;
        case 1000000U: return 0010010U;
        case 1152000U: return 0010011U;
        case 1500000U: return 0010012U;
        case 2000000U: return 0010013U;
        case 2500000U: return 0010014U;
        case 3000000U: return 0010015U;
        case 3500000U: return 0010016U;
        case 4000000U: return 0010017U;
        default:       return VTTY_BOTHER;
    }
}

static size_t vtty_enumerate_device_ports(
        const struct usb_parsed_desc *desc,
        struct vtty_probed_port *out,
        size_t cap) {
    if (!desc || !out || cap == 0U) return 0U;

    size_t count = 0U;
    bool used[USB_MAX_INTERFACES];
    memset(used, 0, sizeof(used));

    /* Pass 1: CDC-ACM interfaces -> ttyACM<N> */
    for (size_t i = 0U; i < desc->num_ifaces && count < cap; i++) {
        if (used[i]) continue;
        const struct usb_iface_info *ci = &desc->ifaces[i];
        if (ci->iface_class != USB_CLASS_COMM || ci->iface_subclass != USB_SUBCLASS_ACM) {
            continue;
        }
        size_t di_idx = desc->num_ifaces;
        if (ci->cdc_union_data_iface >= 0) {
            for (size_t j = 0U; j < desc->num_ifaces; j++) {
                if (!used[j] && (int)desc->ifaces[j].iface_num == ci->cdc_union_data_iface &&
                    desc->ifaces[j].bulk_in_ep && desc->ifaces[j].bulk_out_ep) {
                    di_idx = j;
                    break;
                }
            }
        }
        if (di_idx == desc->num_ifaces) {
            for (size_t j = i + 1U; j < desc->num_ifaces; j++) {
                if (!used[j] && desc->ifaces[j].iface_class == USB_CLASS_CDC_DATA &&
                    desc->ifaces[j].bulk_in_ep && desc->ifaces[j].bulk_out_ep) {
                    di_idx = j;
                    break;
                }
            }
        }
        if (di_idx == desc->num_ifaces) {
            for (size_t j = 0U; j < desc->num_ifaces; j++) {
                if (!used[j] && desc->ifaces[j].iface_class == USB_CLASS_CDC_DATA &&
                    desc->ifaces[j].bulk_in_ep && desc->ifaces[j].bulk_out_ep) {
                    di_idx = j;
                    break;
                }
            }
        }
        if (di_idx == desc->num_ifaces && ci->bulk_in_ep && ci->bulk_out_ep) {
            di_idx = i;
        }
        if (di_idx == desc->num_ifaces) continue;

        used[i] = true;
        used[di_idx] = true;
        const struct usb_iface_info *di = &desc->ifaces[di_idx];

        struct vtty_probed_port *p = &out[count++];
        memset(p, 0, sizeof(*p));
        p->kind = VTTY_KIND_ACM;
        p->cfg.driver = DRV_CDC;
        p->cfg.vid = desc->vid;
        p->cfg.pid = desc->pid;
        p->cfg.ctrl_iface = (int)ci->iface_num;
        p->cfg.data_iface = (int)di->iface_num;
        p->cfg.bulk_in_ep = di->bulk_in_ep;
        p->cfg.bulk_in_mps = di->bulk_in_mps ? di->bulk_in_mps : 64U;
        p->cfg.bulk_out_ep = di->bulk_out_ep;
        p->cfg.bulk_out_mps = di->bulk_out_mps ? di->bulk_out_mps : 64U;
    }

    if (count > 0U) {
        return count;
    }

    /* Pass 2: Known vendor USB-to-Serial chipsets -> ttyUSB<N> */
    enum serial_driver_type drv = DRV_AUTO;
    if (desc->vid == 0x0403U &&
        (desc->pid == 0x6001U || desc->pid == 0x6010U || desc->pid == 0x6011U ||
         desc->pid == 0x6014U || desc->pid == 0x6015U)) {
        drv = DRV_FTDI;
    } else if (desc->vid == 0x10C4U &&
               (desc->pid == 0xEA60U || desc->pid == 0xEA70U || desc->pid == 0xEA71U)) {
        drv = DRV_CP210X;
    } else if (desc->vid == 0x067BU &&
               (desc->pid == 0x2303U || desc->pid == 0x23A3U || desc->pid == 0x23C3U)) {
        drv = DRV_PL2303;
    } else if (desc->vid == 0x1A86U &&
               (desc->pid == 0x7523U || desc->pid == 0x5523U || desc->pid == 0x7522U ||
                desc->pid == 0x55D3U || desc->pid == 0x55D4U)) {
        drv = DRV_CH340;
    }

    if (drv == DRV_AUTO) return 0U;

    bool has_vendor_bulk = false;
    for (size_t i = 0U; i < desc->num_ifaces; i++) {
        if (desc->ifaces[i].iface_class == 0xFFU &&
            desc->ifaces[i].bulk_in_ep && desc->ifaces[i].bulk_out_ep) {
            has_vendor_bulk = true;
            break;
        }
    }

    for (size_t i = 0U; i < desc->num_ifaces && count < cap; i++) {
        const struct usb_iface_info *ifc = &desc->ifaces[i];
        if (!ifc->bulk_in_ep || !ifc->bulk_out_ep) continue;
        if (has_vendor_bulk && ifc->iface_class != 0xFFU) continue;

        struct vtty_probed_port *p = &out[count++];
        memset(p, 0, sizeof(*p));
        p->kind = VTTY_KIND_USB;
        p->cfg.driver = drv;
        p->cfg.vid = desc->vid;
        p->cfg.pid = desc->pid;
        p->cfg.ctrl_iface = (int)ifc->iface_num;
        p->cfg.data_iface = (int)ifc->iface_num;
        p->cfg.bulk_in_ep = ifc->bulk_in_ep;
        p->cfg.bulk_in_mps = ifc->bulk_in_mps ? ifc->bulk_in_mps : 64U;
        p->cfg.bulk_out_ep = ifc->bulk_out_ep;
        p->cfg.bulk_out_mps = ifc->bulk_out_mps ? ifc->bulk_out_mps : 64U;
        p->cfg.ftdi_multi_channel = (desc->vid == 0x0403U &&
                                     (desc->pid == 0x6010U || desc->pid == 0x6011U)) ||
                                    (desc->num_ifaces > 1U && drv == DRV_FTDI);
        p->cfg.pl2303_is_hxn = (desc->vid == 0x067BU &&
                                (desc->pid == 0x23A3U || desc->pid == 0x23C3U));
    }

    return count;
}

static bool vtty_parse_peer_addr(
        const struct sockaddr_un *peer,
        socklen_t peer_len,
        uint8_t *kind_out,
        uint8_t *idx_out,
        bool *writable_out,
        uint64_t *cookie_out) {
    if (!peer || peer->sun_family != AF_UNIX) return false;
    size_t hdr_off = offsetof(struct sockaddr_un, sun_path);
    if ((size_t)peer_len <= hdr_off + 1U) return false;
    if (peer->sun_path[0] != '\0') return false;

    const char *p = &peer->sun_path[1];
    size_t len = (size_t)peer_len - hdr_off - 1U;
    if (len < 25U || len > 26U) return false;
    if (memcmp(p, VTTY_ADDR_PREFIX, VTTY_ADDR_PREFIX_LEN) != 0) return false;

    size_t pos = VTTY_ADDR_PREFIX_LEN;
    uint8_t kind = 0U;
    if (p[pos] == 'a') kind = VTTY_KIND_ACM;
    else if (p[pos] == 'u') kind = VTTY_KIND_USB;
    else return false;
    pos++;

    unsigned int idx = 0U;
    if (p[pos] < '0' || p[pos] > '9') return false;
    if (pos + 1U < len && p[pos + 1U] >= '0' && p[pos + 1U] <= '9') {
        if (p[pos] == '0') return false; /* Reject leading zeros like "00" or "01" */
        idx = (unsigned int)(p[pos] - '0') * 10U + (unsigned int)(p[pos + 1U] - '0');
        pos += 2U;
    } else {
        idx = (unsigned int)(p[pos] - '0');
        pos += 1U;
    }
    if (idx >= VTTY_MAX_PORTS) return false;

    if (pos + 18U != len) return false; /* <r|w> + ':' + 16 hex digits */
    bool writable = false;
    if (p[pos] == 'w') writable = true;
    else if (p[pos] == 'r') writable = false;
    else return false;
    pos++;

    if (p[pos] != ':') return false;
    pos++;

    uint64_t cookie = 0ULL;
    for (size_t i = 0U; i < 16U; i++) {
        char c = p[pos + i];
        unsigned int nib;
        if (c >= '0' && c <= '9') nib = (unsigned int)(c - '0');
        else if (c >= 'a' && c <= 'f') nib = (unsigned int)(c - 'a') + 10U;
        else if (c >= 'A' && c <= 'F') nib = (unsigned int)(c - 'A') + 10U;
        else return false;
        cookie = (cookie << 4) | (uint64_t)nib;
    }

    *kind_out = kind;
    *idx_out = (uint8_t)idx;
    *writable_out = writable;
    *cookie_out = cookie;
    return true;
}

/* Circular ring buffer helpers (O(1), zero memmove) */
struct vtty_ring {
    uint8_t *buf;
    size_t   cap;
    size_t   head;
    size_t   len;
};

static size_t vtty_ring_push(struct vtty_ring *r, const uint8_t *data, size_t n) {
    if (!r || !r->buf || n == 0U || r->len >= r->cap) return 0U;
    size_t avail = r->cap - r->len;
    if (n > avail) n = avail;
    size_t tail = (r->head + r->len) % r->cap;
    size_t first = r->cap - tail;
    if (first > n) first = n;
    memcpy(r->buf + tail, data, first);
    if (n > first) {
        memcpy(r->buf, data + first, n - first);
    }
    r->len += n;
    return n;
}

static size_t vtty_ring_peek(const struct vtty_ring *r, const uint8_t **ptr_out) {
    if (!r || !r->buf || r->len == 0U) {
        if (ptr_out) *ptr_out = NULL;
        return 0U;
    }
    size_t contig = r->cap - r->head;
    if (contig > r->len) contig = r->len;
    if (ptr_out) *ptr_out = r->buf + r->head;
    return contig;
}

static void vtty_ring_consume(struct vtty_ring *r, size_t n) {
    if (!r || n == 0U) return;
    if (n >= r->len) {
        r->head = 0U;
        r->len = 0U;
    } else {
        r->head = (r->head + n) % r->cap;
        r->len -= n;
    }
}

static void vtty_ring_clear(struct vtty_ring *r) {
    if (!r) return;
    r->head = 0U;
    r->len = 0U;
}

/* Safe path join helpers (avoids snprintf truncation warnings) */
static int vtty_join2(char *out, size_t cap, const char *a, const char *b) {
    size_t la = strlen(a);
    size_t lb = strlen(b);
    bool need_sep = (la > 0U && a[la - 1U] != '/' && b[0] != '/');
    size_t total = la + (need_sep ? 1U : 0U) + lb;
    if (total + 1U > cap) return -ENAMETOOLONG;
    memcpy(out, a, la);
    size_t pos = la;
    if (need_sep) out[pos++] = '/';
    memcpy(out + pos, b, lb);
    out[pos + lb] = '\0';
    return 0;
}

static int vtty_join3(char *out, size_t cap, const char *a, const char *b, const char *c) {
    char tmp[PATH_MAX];
    int rc = vtty_join2(tmp, sizeof(tmp), a, b);
    if (rc < 0) return rc;
    return vtty_join2(out, cap, tmp, c);
}

static int vtty_mkdir_p(const char *path, mode_t mode) {
    if (mkdir(path, mode) == 0) return 0;
    if (errno == EEXIST) {
        struct stat st;
        if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) return 0;
        return -EEXIST;
    }
    return -errno;
}

static unsigned int g_vtty_tmp_seq = 0U;

static int vtty_make_tmp_path(const char *tmp_dir, char *out, size_t cap) {
    char name[64];
    snprintf(name, sizeof(name), ".vtty-tmp-%ld-%u", (long)getpid(), ++g_vtty_tmp_seq);
    return vtty_join2(out, cap, tmp_dir, name);
}

static int vtty_write_file_atomic(
        const char *tmp_dir,
        const char *dst_path,
        const void *data,
        size_t len,
        mode_t mode) {
    char tmp_path[PATH_MAX];
    int rc = vtty_make_tmp_path(tmp_dir, tmp_path, sizeof(tmp_path));
    if (rc < 0) return rc;

    int fd = open(tmp_path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode);
    if (fd < 0) return -errno;

    const uint8_t *p = (const uint8_t *)data;
    size_t written = 0U;
    while (written < len) {
        ssize_t n = write(fd, p + written, len - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            int err = errno;
            close(fd);
            (void)unlink(tmp_path);
            return -err;
        }
        written += (size_t)n;
    }
    (void)fchmod(fd, mode);
    if (close(fd) != 0) {
        int err = errno;
        (void)unlink(tmp_path);
        return -err;
    }
    if (rename(tmp_path, dst_path) != 0) {
        int err = errno;
        (void)unlink(tmp_path);
        return -err;
    }
    return 0;
}

static int vtty_symlink_atomic(const char *tmp_dir, const char *target, const char *link_path) {
    char tmp_path[PATH_MAX];
    int rc = vtty_make_tmp_path(tmp_dir, tmp_path, sizeof(tmp_path));
    if (rc < 0) return rc;
    if (symlink(target, tmp_path) != 0) return -errno;
    if (rename(tmp_path, link_path) != 0) {
        int err = errno;
        (void)unlink(tmp_path);
        return -err;
    }
    return 0;
}

static void vtty_remove_tree_children(const char *dir_path) {
    DIR *d = opendir(dir_path);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        char child[PATH_MAX];
        if (vtty_join2(child, sizeof(child), dir_path, ent->d_name) != 0) continue;
        struct stat st;
        if (lstat(child, &st) == 0 && S_ISDIR(st.st_mode)) {
            vtty_remove_tree_children(child);
            (void)rmdir(child);
        } else {
            (void)unlink(child);
        }
    }
    closedir(d);
}

static void vtty_sanitize_str(const char *src, char *dst, size_t cap) {
    if (!dst || cap == 0U) return;
    dst[0] = '\0';
    if (!src) return;
    size_t pos = 0U;
    for (const unsigned char *p = (const unsigned char *)src; *p != '\0' && pos + 1U < cap; p++) {
        if (*p == '\r' || *p == '\n') break;
        if (*p >= 0x20U && *p != 0x7FU) {
            dst[pos++] = (char)*p;
        }
    }
    while (pos > 0U && dst[pos - 1U] == ' ') pos--;
    dst[pos] = '\0';
}

static bool vtty_read_sysfs_text(const char *dir, const char *file, char *out, size_t cap) {
    out[0] = '\0';
    char path[PATH_MAX];
    if (vtty_join2(path, sizeof(path), dir, file) != 0) return false;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    char raw[256];
    ssize_t n;
    do {
        n = read(fd, raw, sizeof(raw) - 1U);
    } while (n < 0 && errno == EINTR);
    close(fd);
    if (n <= 0) return false;
    raw[n] = '\0';
    vtty_sanitize_str(raw, out, cap);
    return out[0] != '\0';
}

static ssize_t vtty_read_sysfs_bin(const char *dir, const char *file, uint8_t *buf, size_t cap) {
    char path[PATH_MAX];
    if (vtty_join2(path, sizeof(path), dir, file) != 0) return -ENAMETOOLONG;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -errno;
    size_t total = 0U;
    while (total < cap) {
        ssize_t n = read(fd, buf + total, cap - total);
        if (n < 0) {
            if (errno == EINTR) continue;
            int err = errno;
            close(fd);
            return (total > 0U) ? (ssize_t)total : -err;
        }
        if (n == 0) break;
        total += (size_t)n;
    }
    close(fd);
    return (ssize_t)total;
}

static bool vtty_parse_bus_dev_dirname(const char *name, uint16_t *bus_out, uint16_t *dev_out) {
    const char *dash = strchr(name, '-');
    if (!dash || dash == name || strchr(dash + 1, '-') != NULL) return false;
    char bstr[16];
    size_t blen = (size_t)(dash - name);
    if (blen >= sizeof(bstr)) return false;
    memcpy(bstr, name, blen);
    bstr[blen] = '\0';
    uint32_t b = 0U, d = 0U;
    if (!parse_u32_range(bstr, 1U, VUSB_MAX_BUS, &b)) return false;
    if (!parse_u32_range(dash + 1, 1U, VUSB_MAX_DEV, &d)) return false;
    *bus_out = (uint16_t)b;
    *dev_out = (uint16_t)d;
    return true;
}

static bool vtty_parse_hex16(const char *s, uint16_t *out) {
    if (!s || !*s) return false;
    errno = 0;
    char *end = NULL;
    unsigned long v = strtoul(s, &end, 16);
    if (errno != 0 || !end || *end != '\0' || v > 0xFFFFUL) return false;
    *out = (uint16_t)v;
    return true;
}

/* Real Linux usbfs async URB backend (compiled out only in unit tests that inject mock) */
#ifndef ORONIX_USB_SERIAL_TEST
static int vtty_set_sock_timeout_ms(int fd, int optname, long timeout_ms) {
    struct timeval tv;
    tv.tv_sec = timeout_ms / 1000L;
    tv.tv_usec = (timeout_ms % 1000L) * 1000L;
    return setsockopt(fd, SOL_SOCKET, optname, &tv, sizeof(tv));
}

static int vtty_vusb_open_via_sock(const char *sock_path, uint16_t bus, uint16_t dev, int *fd_out) {
    *fd_out = -1;
    if (!sock_path || !sock_path[0]) return -ENOENT;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    size_t plen = strlen(sock_path);
    if (plen == 0U || plen >= sizeof(addr.sun_path)) return -EINVAL;
    memcpy(addr.sun_path, sock_path, plen + 1U);

    int sfd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (sfd < 0) return -errno;
    (void)vtty_set_sock_timeout_ms(sfd, SO_SNDTIMEO, VUSB_CTL_TIMEOUT_MS);
    (void)vtty_set_sock_timeout_ms(sfd, SO_RCVTIMEO, VUSB_CTL_TIMEOUT_MS);

    int rc;
    do {
        rc = connect(sfd, (struct sockaddr *)&addr, sizeof(addr));
    } while (rc < 0 && errno == EINTR);
    if (rc < 0) {
        int err = errno;
        close(sfd);
        return -err;
    }

    struct vusb_ctl_req req;
    memset(&req, 0, sizeof(req));
    req.magic = VUSB_CTL_MAGIC;
    req.version = VUSB_PROTO_VER;
    req.op = VUSB_OP_OPEN;
    req.bus = bus;
    req.dev = dev;
    req.flags = (uint32_t)O_RDWR;

    ssize_t sent;
    do {
        sent = send(sfd, &req, sizeof(req), MSG_NOSIGNAL);
    } while (sent < 0 && errno == EINTR);
    if (sent != (ssize_t)sizeof(req)) {
        int err = (sent < 0) ? errno : EIO;
        close(sfd);
        return -err;
    }

    uint8_t buf[sizeof(struct vusb_ctl_resp) + 256U];
    union {
        char buf[CMSG_SPACE(sizeof(int) * 4)];
        struct cmsghdr align;
    } cmsg_u;
    memset(&cmsg_u, 0, sizeof(cmsg_u));

    struct iovec iov = { buf, sizeof(buf) };
    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cmsg_u.buf;
    msg.msg_controllen = sizeof(cmsg_u.buf);

    ssize_t n;
    do {
        n = recvmsg(sfd, &msg, MSG_CMSG_CLOEXEC);
    } while (n < 0 && errno == EINTR);
    int saved_err = errno;
    close(sfd);

    if (n < 0) return -saved_err;

    int recv_fd = -1;
    for (struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
         cmsg != NULL;
         cmsg = CMSG_NXTHDR(&msg, cmsg)) {
        if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) {
            size_t dlen = (cmsg->cmsg_len > CMSG_LEN(0))
                ? (size_t)(cmsg->cmsg_len - CMSG_LEN(0)) : 0U;
            size_t cnt = dlen / sizeof(int);
            for (size_t i = 0U; i < cnt; i++) {
                int tmp_fd = -1;
                memcpy(&tmp_fd, CMSG_DATA(cmsg) + i * sizeof(int), sizeof(int));
                if (tmp_fd >= 0) {
                    if (recv_fd < 0) recv_fd = tmp_fd;
                    else close(tmp_fd);
                }
            }
        }
    }

    if ((size_t)n < sizeof(struct vusb_ctl_resp)) {
        if (recv_fd >= 0) close(recv_fd);
        return -EPROTO;
    }
    struct vusb_ctl_resp resp;
    memcpy(&resp, buf, sizeof(resp));
    if (resp.magic != VUSB_CTL_MAGIC || resp.version != VUSB_PROTO_VER) {
        if (recv_fd >= 0) close(recv_fd);
        return -EPROTO;
    }
    if (resp.err < 0) {
        if (recv_fd >= 0) close(recv_fd);
        return resp.err;
    }
    if ((resp.flags & VUSB_RESP_F_HAS_FD) == 0U || recv_fd < 0) {
        if (recv_fd >= 0) close(recv_fd);
        return -EIO;
    }
    *fd_out = recv_fd;
    return 0;
}

#define VTTY_USBFS_URB_POOL (VTTY_NUM_RX_URBS + VTTY_NUM_TX_URBS)

struct vtty_usbfs_backend_ctx {
    const char *usb_sock_path;
};

struct vtty_usbfs_dev {
    struct usbfs_ctx uctx;
    struct usbdevfs_urb urbs[VTTY_USBFS_URB_POOL];
    bool used[VTTY_USBFS_URB_POOL];
};

static int vtty_usbfs_open_dev(
        void *vctx,
        uint16_t bus,
        uint16_t dev,
        const struct usb_serial_device_cfg *cfg,
        void **out_dev_ctx,
        int *out_poll_fd,
        short *out_poll_events) {
    (void)cfg;
    struct vtty_usbfs_backend_ctx *bctx = (struct vtty_usbfs_backend_ctx *)vctx;
    char dev_path[64];
    snprintf(dev_path, sizeof(dev_path), "/dev/bus/usb/%03u/%03u",
             (unsigned)bus, (unsigned)dev);

    int fd = open(dev_path, O_RDWR | O_CLOEXEC);
    int open_err = (fd < 0) ? errno : 0;
    if (fd < 0 && (open_err == ENOENT || open_err == ENXIO || open_err == ENODEV) &&
        bctx && bctx->usb_sock_path && bctx->usb_sock_path[0] != '\0') {
        int fb_rc = vtty_vusb_open_via_sock(bctx->usb_sock_path, bus, dev, &fd);
        if (fb_rc == 0 && fd >= 0) {
            open_err = 0;
        } else if (fb_rc < 0 && fb_rc != -ENOENT && fb_rc != -ECONNREFUSED) {
            open_err = -fb_rc;
        }
    }
    if (fd < 0) return -(open_err ? open_err : EIO);

    struct vtty_usbfs_dev *d = (struct vtty_usbfs_dev *)calloc(1U, sizeof(*d));
    if (!d) {
        close(fd);
        return -ENOMEM;
    }
    d->uctx.fd = fd;
    *out_dev_ctx = d;
    *out_poll_fd = fd;
    *out_poll_events = POLLOUT;
    return 0;
}

static void vtty_usbfs_discard_all(void *vctx, void *dev_ctx) {
    (void)vctx;
    struct vtty_usbfs_dev *d = (struct vtty_usbfs_dev *)dev_ctx;
    if (!d || d->uctx.fd < 0) return;
    for (size_t i = 0U; i < VTTY_USBFS_URB_POOL; i++) {
        if (d->used[i]) {
            (void)ioctl(d->uctx.fd, USBDEVFS_DISCARDURB, &d->urbs[i]);
        }
    }
    for (int spins = 0; spins < 16; spins++) {
        struct usbdevfs_urb *reaped = NULL;
        int rc = ioctl(d->uctx.fd, USBDEVFS_REAPURBNDELAY, &reaped);
        if (rc < 0) {
            if (errno == EINTR) continue;
            break;
        }
        for (size_t i = 0U; i < VTTY_USBFS_URB_POOL; i++) {
            if (&d->urbs[i] == reaped) {
                d->used[i] = false;
                break;
            }
        }
    }
    for (size_t i = 0U; i < VTTY_USBFS_URB_POOL; i++) {
        d->used[i] = false;
    }
}

static int vtty_usbfs_discard_all_cb(void *vctx, void *dev_ctx) {
    vtty_usbfs_discard_all(vctx, dev_ctx);
    return 0;
}

static void vtty_usbfs_close_dev(void *vctx, void *dev_ctx) {
    struct vtty_usbfs_dev *d = (struct vtty_usbfs_dev *)dev_ctx;
    if (!d) return;
    vtty_usbfs_discard_all(vctx, dev_ctx);
    if (d->uctx.fd >= 0) {
        close(d->uctx.fd);
        d->uctx.fd = -1;
    }
    free(d);
}

static void vtty_usbfs_fill_transport(void *vctx, void *dev_ctx, struct usb_transport *t) {
    (void)vctx;
    struct vtty_usbfs_dev *d = (struct vtty_usbfs_dev *)dev_ctx;
    *t = make_usbfs_transport(&d->uctx);
}

static int vtty_usbfs_submit_urb(
        struct vtty_usbfs_dev *d,
        uint8_t ep,
        void *buf,
        size_t len,
        void *tag) {
    if (!d || d->uctx.fd < 0) return -ENODEV;
    size_t slot = VTTY_USBFS_URB_POOL;
    for (size_t i = 0U; i < VTTY_USBFS_URB_POOL; i++) {
        if (!d->used[i]) {
            slot = i;
            break;
        }
    }
    if (slot == VTTY_USBFS_URB_POOL) return -EBUSY;

    struct usbdevfs_urb *u = &d->urbs[slot];
    memset(u, 0, sizeof(*u));
    u->type = USBDEVFS_URB_TYPE_BULK;
    u->endpoint = ep;
    u->buffer = buf;
    u->buffer_length = (int)len;
    u->usercontext = tag;

    int rc;
    do {
        rc = ioctl(d->uctx.fd, USBDEVFS_SUBMITURB, u);
    } while (rc < 0 && errno == EINTR);
    if (rc < 0) return -errno;
    d->used[slot] = true;
    return 0;
}

static int vtty_usbfs_submit_rx(void *vctx, void *dev_ctx, uint8_t ep,
                                uint8_t *buf, size_t len, void *tag) {
    (void)vctx;
    return vtty_usbfs_submit_urb((struct vtty_usbfs_dev *)dev_ctx, ep, buf, len, tag);
}

static int vtty_usbfs_submit_tx(void *vctx, void *dev_ctx, uint8_t ep,
                                const uint8_t *buf, size_t len, void *tag) {
    (void)vctx;
    return vtty_usbfs_submit_urb((struct vtty_usbfs_dev *)dev_ctx, ep, (void *)buf, len, tag);
}

static int vtty_usbfs_reap_urb(void *vctx, void *dev_ctx,
                               void **out_tag, int *out_status, size_t *out_actual_len) {
    (void)vctx;
    struct vtty_usbfs_dev *d = (struct vtty_usbfs_dev *)dev_ctx;
    if (!d || d->uctx.fd < 0) return -ENODEV;

    struct usbdevfs_urb *reaped = NULL;
    int rc;
    do {
        rc = ioctl(d->uctx.fd, USBDEVFS_REAPURBNDELAY, &reaped);
    } while (rc < 0 && errno == EINTR);
    if (rc < 0) {
        if (errno == EAGAIN) return 0;
        return -errno;
    }
    if (!reaped) return 0;

    for (size_t i = 0U; i < VTTY_USBFS_URB_POOL; i++) {
        if (&d->urbs[i] == reaped) {
            d->used[i] = false;
            break;
        }
    }
    *out_tag = reaped->usercontext;
    *out_status = reaped->status;
    *out_actual_len = (reaped->actual_length > 0) ? (size_t)reaped->actual_length : 0U;
    return 1;
}
#endif /* !ORONIX_USB_SERIAL_TEST */

/* Uevent subscriber over usb.sock (VUSB_OP_SUBSCRIBE_UEVENT) */
static int vtty_subscribe_uevent(const char *sock_path) {
    if (!sock_path || !sock_path[0]) return -1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    size_t plen = strlen(sock_path);
    if (plen == 0U || plen >= sizeof(addr.sun_path)) return -1;
    memcpy(addr.sun_path, sock_path, plen + 1U);

    int sfd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (sfd < 0) return -1;

    struct timeval tv;
    tv.tv_sec = 0;
    tv.tv_usec = 500000; /* 500ms handshake cap */
    (void)setsockopt(sfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    (void)setsockopt(sfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    int rc;
    do {
        rc = connect(sfd, (struct sockaddr *)&addr, sizeof(addr));
    } while (rc < 0 && errno == EINTR);
    if (rc < 0) {
        close(sfd);
        return -1;
    }

    struct vusb_ctl_req req;
    memset(&req, 0, sizeof(req));
    req.magic = VUSB_CTL_MAGIC;
    req.version = VUSB_PROTO_VER;
    req.op = VUSB_OP_SUBSCRIBE_UEVENT;

    ssize_t sent;
    do {
        sent = send(sfd, &req, sizeof(req), MSG_NOSIGNAL);
    } while (sent < 0 && errno == EINTR);
    if (sent != (ssize_t)sizeof(req)) {
        close(sfd);
        return -1;
    }

    uint8_t rbuf[sizeof(struct vusb_ctl_resp) + 256U];
    ssize_t n;
    do {
        n = recv(sfd, rbuf, sizeof(rbuf), 0);
    } while (n < 0 && errno == EINTR);
    if (n < (ssize_t)sizeof(struct vusb_ctl_resp)) {
        close(sfd);
        return -1;
    }

    struct vusb_ctl_resp resp;
    memcpy(&resp, rbuf, sizeof(resp));
    if (resp.magic != VUSB_CTL_MAGIC || resp.version != VUSB_PROTO_VER || resp.err != 0) {
        close(sfd);
        return -1;
    }

    int fl = fcntl(sfd, F_GETFL);
    if (fl < 0 || fcntl(sfd, F_SETFL, fl | O_NONBLOCK) < 0) {
        close(sfd);
        return -1;
    }
    return sfd;
}

/* vtty-daemon runtime structures */
enum vtty_slot_state {
    SLOT_FREE = 0,
    SLOT_ACTIVE,
    SLOT_RESERVED
};

struct vtty_urb_slot {
    bool    is_tx;
    bool    in_flight;
    uint8_t idx;
    size_t  submitted_len;
    uint8_t buf[USB_BULK_BUF_SIZE];
};

struct vtty_port_io {
    struct vtty_urb_slot rx_urbs[VTTY_NUM_RX_URBS];
    struct vtty_urb_slot tx_urbs[VTTY_NUM_TX_URBS];
    uint8_t tx_storage[VTTY_TX_RING_CAP];
    struct vtty_ring tx_ring;
};

struct vtty_client {
    int      fd;
    uint64_t cookie;
    bool     writable;
    uint8_t  flock_mode; /* 0, VTTY_LOCK_SH, or VTTY_LOCK_EX */
    uint8_t  rx_storage[VTTY_CLIENT_RX_RING_CAP];
    struct vtty_ring rx_ring; /* bytes queued from USB -> client data socket */
};

struct vtty_port {
    uint8_t kind;            /* VTTY_KIND_ACM or VTTY_KIND_USB */
    uint8_t idx;             /* 0..VTTY_MAX_PORTS-1 */
    enum vtty_slot_state state;

    /* Attached / reserved USB identity */
    uint16_t bus;
    uint16_t dev;
    uint8_t  config_value;
    struct usb_serial_device_cfg dev_cfg;
    char     sysfs_node[32];    /* "<bus>-<dev>" */
    char     serial_str[128];
    char     manufacturer[128];
    char     product[128];
    uint64_t unplugged_ms;

    /* Lazy-claimed USB runtime state */
    bool     usb_open;
    void    *dev_ctx;
    int      poll_fd;
    short    poll_events;
    struct usb_serial_handle serial;
    struct vtty_termios2 tio;
    struct vtty_port_io *io;
    size_t   tx_inflight_count;
    size_t   tx_inflight_bytes;

    /* Exclusive flag & open clients */
    bool     exclusive;
    uint64_t excl_cookie;
    struct vtty_client *clients[VTTY_MAX_CLIENTS_PORT];
    size_t   num_clients;
};

enum vtty_pending_kind {
    PEND_NONE = 0,
    PEND_DRAIN,
    PEND_BREAK,
    PEND_FLOCK
};

struct vtty_ctl_conn {
    int      fd;
    enum vtty_pending_kind pend;
    struct vtty_ctl_req req;
    uint8_t  in_payload[VTTY_MAX_PAYLOAD];
    uint64_t deadline_ms;
};

struct vtty_daemon {
    struct vtty_daemon_opts opts;
    struct vtty_usb_backend backend;
    char     vtty_dir[PATH_MAX];
    char     sys_usb_dir[PATH_MAX];
    char     sys_usb_link_base[PATH_MAX];
    uint64_t grace_ms;
    uint64_t rescan_ms;

    int      ctl_listen_fd;
    int      data_listen_fd;
    int      uevent_fd;
    uint64_t next_uevent_retry_ms;
    uint64_t next_rescan_ms;

    struct vtty_port ports[VTTY_TOTAL_SLOTS];
    struct vtty_ctl_conn ctls[VTTY_MAX_CTL_CONNS];
    size_t   num_ctls;
};

static struct vtty_port *vtty_get_port(struct vtty_daemon *d, uint8_t kind, uint8_t idx) {
    if (idx >= VTTY_MAX_PORTS) return NULL;
    if (kind == VTTY_KIND_ACM) return &d->ports[idx];
    if (kind == VTTY_KIND_USB) return &d->ports[VTTY_MAX_PORTS + idx];
    return NULL;
}

static void vtty_port_name(const struct vtty_port *p, char *buf, size_t cap) {
    snprintf(buf, cap, "%s%u",
             (p->kind == VTTY_KIND_ACM) ? "ttyACM" : "ttyUSB",
             (unsigned)p->idx);
}

static uint32_t vtty_port_major(const struct vtty_port *p) {
    return (p->kind == VTTY_KIND_ACM) ? VTTY_ACM_MAJOR : VTTY_USB_MAJOR;
}

static struct vtty_client *vtty_find_client(struct vtty_port *p, uint64_t cookie) {
    for (size_t i = 0U; i < p->num_clients; i++) {
        if (p->clients[i]->cookie == cookie) return p->clients[i];
    }
    return NULL;
}

static void vtty_init_default_termios(struct vtty_termios2 *tio) {
    memset(tio, 0, sizeof(*tio));
    tio->c_cflag = VTTY_B115200 | VTTY_CS8 | VTTY_CREAD | VTTY_HUPCL | VTTY_CLOCAL;
    tio->c_cc[VTTY_VMIN_IDX] = 1U;
    tio->c_cc[VTTY_VTIME_IDX] = 0U;
    tio->c_ispeed = 115200U;
    tio->c_ospeed = 115200U;
}

/* Populate <vttyDir> files and symlinks atomically for an active port */
static int vtty_publish_port_files(struct vtty_daemon *d, const struct vtty_port *p) {
    char pname[32];
    vtty_port_name(p, pname, sizeof(pname));
    uint32_t major = vtty_port_major(p);

    char path[PATH_MAX];
    char target[PATH_MAX];

    /* 1. <vttyDir>/sys-class-tty/<pname>/ (build in temp dir & rename if new) */
    char sys_tty_dir[PATH_MAX];
    if (vtty_join3(sys_tty_dir, sizeof(sys_tty_dir), d->vtty_dir, "sys-class-tty", pname) != 0) {
        return -ENAMETOOLONG;
    }

    char dev_txt[32];
    int dev_len = snprintf(dev_txt, sizeof(dev_txt), "%u:%u\n", (unsigned)major, (unsigned)p->idx);
    char uev_txt[128];
    int uev_len = snprintf(uev_txt, sizeof(uev_txt),
                           "MAJOR=%u\nMINOR=%u\nDEVNAME=%s\n",
                           (unsigned)major, (unsigned)p->idx, pname);

    char if_sub[64];
    snprintf(if_sub, sizeof(if_sub), "%s:%u.%d",
             p->sysfs_node, (unsigned)p->config_value, p->dev_cfg.ctrl_iface);
    if (vtty_join3(target, sizeof(target), d->sys_usb_link_base, p->sysfs_node, if_sub) != 0) {
        return -ENAMETOOLONG;
    }

    struct stat st;
    if (lstat(sys_tty_dir, &st) != 0) {
        /* Build staged directory in d->vtty_dir and rename atomically into sys-class-tty/ */
        char stage_dir[PATH_MAX];
        if (vtty_make_tmp_path(d->vtty_dir, stage_dir, sizeof(stage_dir)) != 0) return -ENAMETOOLONG;
        if (mkdir(stage_dir, 0755) != 0) return -errno;

        int rc = 0;
        if (vtty_join2(path, sizeof(path), stage_dir, "dev") == 0) {
            rc = vtty_write_file_atomic(d->vtty_dir, path, dev_txt, (size_t)dev_len, 0444);
        }
        if (rc == 0 && vtty_join2(path, sizeof(path), stage_dir, "uevent") == 0) {
            rc = vtty_write_file_atomic(d->vtty_dir, path, uev_txt, (size_t)uev_len, 0444);
        }
        if (rc == 0 && vtty_join2(path, sizeof(path), stage_dir, "subsystem") == 0) {
            rc = vtty_symlink_atomic(d->vtty_dir, "/sys/class/tty", path);
        }
        if (rc == 0 && vtty_join2(path, sizeof(path), stage_dir, "device") == 0) {
            rc = vtty_symlink_atomic(d->vtty_dir, target, path);
        }
        if (rc == 0 && rename(stage_dir, sys_tty_dir) != 0) {
            rc = -errno;
        }
        if (rc != 0) {
            vtty_remove_tree_children(stage_dir);
            (void)rmdir(stage_dir);
            return rc;
        }
    } else {
        if (vtty_join2(path, sizeof(path), sys_tty_dir, "dev") == 0) {
            (void)vtty_write_file_atomic(d->vtty_dir, path, dev_txt, (size_t)dev_len, 0444);
        }
        if (vtty_join2(path, sizeof(path), sys_tty_dir, "uevent") == 0) {
            (void)vtty_write_file_atomic(d->vtty_dir, path, uev_txt, (size_t)uev_len, 0444);
        }
        if (vtty_join2(path, sizeof(path), sys_tty_dir, "subsystem") == 0) {
            (void)vtty_symlink_atomic(d->vtty_dir, "/sys/class/tty", path);
        }
        if (vtty_join2(path, sizeof(path), sys_tty_dir, "device") == 0) {
            (void)vtty_symlink_atomic(d->vtty_dir, target, path);
        }
    }

    /* 2. <vttyDir>/sys-dev-char/<major>:<idx> -> ../../class/tty/<pname> */
    char char_name[32];
    snprintf(char_name, sizeof(char_name), "%u:%u", (unsigned)major, (unsigned)p->idx);
    char char_target[64];
    snprintf(char_target, sizeof(char_target), "../../class/tty/%s", pname);
    if (vtty_join3(path, sizeof(path), d->vtty_dir, "sys-dev-char", char_name) == 0) {
        (void)vtty_symlink_atomic(d->vtty_dir, char_target, path);
    }

    /* 3. <vttyDir>/udev-data/c<major>:<idx> */
    char udev_name[32];
    snprintf(udev_name, sizeof(udev_name), "c%u:%u", (unsigned)major, (unsigned)p->idx);
    char udev_buf[1024];
    size_t ulen = 0U;
    int w = snprintf(udev_buf, sizeof(udev_buf),
                     "E:MAJOR=%u\n"
                     "E:MINOR=%u\n"
                     "E:SUBSYSTEM=tty\n"
                     "E:DEVNAME=/dev/%s\n"
                     "E:ID_BUS=usb\n"
                     "E:ID_VENDOR_ID=%04x\n"
                     "E:ID_MODEL_ID=%04x\n"
                     "E:ID_USB_INTERFACE_NUM=%02x\n",
                     (unsigned)major, (unsigned)p->idx, pname,
                     (unsigned)p->dev_cfg.vid, (unsigned)p->dev_cfg.pid,
                     (unsigned)(p->dev_cfg.ctrl_iface & 0xFF));
    if (w > 0 && (size_t)w < sizeof(udev_buf)) ulen = (size_t)w;
    if (p->manufacturer[0] != '\0' && ulen < sizeof(udev_buf)) {
        w = snprintf(udev_buf + ulen, sizeof(udev_buf) - ulen, "E:ID_VENDOR=%s\n", p->manufacturer);
        if (w > 0 && ulen + (size_t)w < sizeof(udev_buf)) ulen += (size_t)w;
    }
    if (p->product[0] != '\0' && ulen < sizeof(udev_buf)) {
        w = snprintf(udev_buf + ulen, sizeof(udev_buf) - ulen, "E:ID_MODEL=%s\n", p->product);
        if (w > 0 && ulen + (size_t)w < sizeof(udev_buf)) ulen += (size_t)w;
    }
    if (p->serial_str[0] != '\0' && ulen < sizeof(udev_buf)) {
        w = snprintf(udev_buf + ulen, sizeof(udev_buf) - ulen, "E:ID_SERIAL_SHORT=%s\n", p->serial_str);
        if (w > 0 && ulen + (size_t)w < sizeof(udev_buf)) ulen += (size_t)w;
    }
    if (vtty_join3(path, sizeof(path), d->vtty_dir, "udev-data", udev_name) == 0) {
        (void)vtty_write_file_atomic(d->vtty_dir, path, udev_buf, ulen, 0444);
    }

    /* 4. <vttyDir>/dev/<pname> and <vttyDir>/dev-view/<pname> (0-byte placeholders) */
    if (vtty_join3(path, sizeof(path), d->vtty_dir, "dev", pname) == 0) {
        (void)vtty_write_file_atomic(d->vtty_dir, path, "", 0U, 0660);
    }
    if (vtty_join3(path, sizeof(path), d->vtty_dir, "dev-view", pname) == 0) {
        (void)vtty_write_file_atomic(d->vtty_dir, path, "", 0U, 0660);
    }
    return 0;
}

static void vtty_unpublish_port_files(struct vtty_daemon *d, const struct vtty_port *p) {
    char pname[32];
    vtty_port_name(p, pname, sizeof(pname));
    uint32_t major = vtty_port_major(p);
    char path[PATH_MAX];

    if (vtty_join3(path, sizeof(path), d->vtty_dir, "dev", pname) == 0) {
        (void)unlink(path);
    }
    if (vtty_join3(path, sizeof(path), d->vtty_dir, "dev-view", pname) == 0) {
        (void)unlink(path);
    }
    char char_name[32];
    snprintf(char_name, sizeof(char_name), "%u:%u", (unsigned)major, (unsigned)p->idx);
    if (vtty_join3(path, sizeof(path), d->vtty_dir, "sys-dev-char", char_name) == 0) {
        (void)unlink(path);
    }
    char udev_name[32];
    snprintf(udev_name, sizeof(udev_name), "c%u:%u", (unsigned)major, (unsigned)p->idx);
    if (vtty_join3(path, sizeof(path), d->vtty_dir, "udev-data", udev_name) == 0) {
        (void)unlink(path);
    }
    if (vtty_join3(path, sizeof(path), d->vtty_dir, "sys-class-tty", pname) == 0) {
        vtty_remove_tree_children(path);
        (void)rmdir(path);
    }
}

static int vtty_init_directories(struct vtty_daemon *d) {
    if (vtty_mkdir_p(d->vtty_dir, 0755) != 0) return -errno;

    static const char *const subdirs[] = {
        "dev", "dev-view", "sys-class-tty", "sys-dev-char", "udev-data"
    };
    char path[PATH_MAX];
    for (size_t i = 0U; i < sizeof(subdirs) / sizeof(subdirs[0]); i++) {
        if (vtty_join2(path, sizeof(path), d->vtty_dir, subdirs[i]) != 0) return -ENAMETOOLONG;
        int rc = vtty_mkdir_p(path, 0755);
        if (rc != 0) return rc;
        vtty_remove_tree_children(path);
    }

    /* Populate standard /dev baseline entries inside dev-view/ per Contract B */
    static const char *const base_files[] = {
        "null", "zero", "full", "random", "urandom", "tty", "ptmx"
    };
    for (size_t i = 0U; i < sizeof(base_files) / sizeof(base_files[0]); i++) {
        if (vtty_join3(path, sizeof(path), d->vtty_dir, "dev-view", base_files[i]) == 0) {
            (void)vtty_write_file_atomic(d->vtty_dir, path, "", 0U, 0666);
        }
    }
    static const char *const base_dirs[] = { "pts", "shm", "bus" };
    for (size_t i = 0U; i < sizeof(base_dirs) / sizeof(base_dirs[0]); i++) {
        if (vtty_join3(path, sizeof(path), d->vtty_dir, "dev-view", base_dirs[i]) == 0) {
            (void)vtty_mkdir_p(path, 0755);
        }
    }
    static const struct { const char *name; const char *target; } base_links[] = {
        { "fd",     "/proc/self/fd"   },
        { "stdin",  "/proc/self/fd/0" },
        { "stdout", "/proc/self/fd/1" },
        { "stderr", "/proc/self/fd/2" }
    };
    for (size_t i = 0U; i < sizeof(base_links) / sizeof(base_links[0]); i++) {
        if (vtty_join3(path, sizeof(path), d->vtty_dir, "dev-view", base_links[i].name) == 0) {
            (void)vtty_symlink_atomic(d->vtty_dir, base_links[i].target, path);
        }
    }
    return 0;
}

static void vtty_cleanup_directories(struct vtty_daemon *d) {
    char path[PATH_MAX];
    if (vtty_join2(path, sizeof(path), d->vtty_dir, "ctl") == 0) (void)unlink(path);
    if (vtty_join2(path, sizeof(path), d->vtty_dir, "data") == 0) (void)unlink(path);

    static const char *const subdirs[] = {
        "dev", "dev-view", "sys-class-tty", "sys-dev-char", "udev-data"
    };
    for (size_t i = 0U; i < sizeof(subdirs) / sizeof(subdirs[0]); i++) {
        if (vtty_join2(path, sizeof(path), d->vtty_dir, subdirs[i]) == 0) {
            vtty_remove_tree_children(path);
            (void)rmdir(path);
        }
    }
}

static int vtty_bind_unix_socket(const char *path, int sock_type) {
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    size_t plen = strlen(path);
    if (plen == 0U || plen >= sizeof(addr.sun_path)) return -ENAMETOOLONG;
    memcpy(addr.sun_path, path, plen + 1U);

    (void)unlink(path);
    int fd = socket(AF_UNIX, sock_type | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -errno;

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(fd, 32) != 0) {
        int err = errno;
        close(fd);
        (void)unlink(path);
        return -err;
    }
    (void)chmod(path, 0660);
    return fd;
}

/* Forward declarations for port/ctl mutual helpers */
static void vtty_send_ctl_resp(int fd, int32_t ret, const void *payload, uint32_t out_len);
static void vtty_wake_flock_waiters(struct vtty_daemon *d, struct vtty_port *p);
static void vtty_abort_port_ctl_waiters(struct vtty_daemon *d, const struct vtty_port *p, int32_t err);
static void vtty_complete_drain_waiters(struct vtty_daemon *d, struct vtty_port *p);
static void vtty_port_teardown_usb(struct vtty_daemon *d, struct vtty_port *p, bool hw_alive);

static void vtty_send_open_ack(int fd, int32_t err) {
    struct vtty_open_ack ack;
    ack.magic = VTTY_MAGIC;
    ack.err = err;
    size_t sent = 0U;
    const uint8_t *p = (const uint8_t *)&ack;
    while (sent < sizeof(ack)) {
        ssize_t n = send(fd, p + sent, sizeof(ack) - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        sent += (size_t)n;
    }
}

static void vtty_send_ctl_resp(int fd, int32_t ret, const void *payload, uint32_t out_len) {
    if (out_len > VTTY_MAX_PAYLOAD) out_len = VTTY_MAX_PAYLOAD;
    uint8_t msg[sizeof(struct vtty_ctl_resp) + VTTY_MAX_PAYLOAD];
    struct vtty_ctl_resp resp;
    resp.magic = VTTY_MAGIC;
    resp.ret = ret;
    resp.out_len = (ret >= 0) ? out_len : 0U;
    resp.reserved = 0U;
    memcpy(msg, &resp, sizeof(resp));
    if (resp.out_len > 0U && payload != NULL) {
        memcpy(msg + sizeof(resp), payload, resp.out_len);
    }
    size_t total = sizeof(resp) + resp.out_len;
    ssize_t n;
    do {
        n = send(fd, msg, total, MSG_NOSIGNAL);
    } while (n < 0 && errno == EINTR);
}

static size_t vtty_rx_urb_len(const struct vtty_port *p) {
    size_t req_len = USB_BULK_BUF_SIZE;
    if (p->dev_cfg.driver == DRV_FTDI && p->dev_cfg.bulk_in_mps >= 3U) {
        size_t mps = p->dev_cfg.bulk_in_mps;
        if (mps <= USB_BULK_BUF_SIZE) {
            req_len = (USB_BULK_BUF_SIZE / mps) * mps;
        }
    }
    return req_len;
}

static void vtty_port_submit_rx_urbs(struct vtty_daemon *d, struct vtty_port *p) {
    if (!p->usb_open || !p->io) return;
    size_t rlen = vtty_rx_urb_len(p);
    for (size_t i = 0U; i < VTTY_NUM_RX_URBS; i++) {
        struct vtty_urb_slot *u = &p->io->rx_urbs[i];
        if (u->in_flight) continue;
        u->is_tx = false;
        u->idx = (uint8_t)i;
        u->submitted_len = rlen;
        int rc = d->backend.submit_rx(d->backend.ctx, p->dev_ctx,
                                      p->dev_cfg.bulk_in_ep, u->buf, rlen, u);
        if (rc == 0) {
            u->in_flight = true;
        }
    }
}

static void vtty_port_pump_tx(struct vtty_daemon *d, struct vtty_port *p) {
    if (!p->usb_open || !p->io) return;
    while (p->io->tx_ring.len > 0U) {
        struct vtty_urb_slot *slot = NULL;
        for (size_t i = 0U; i < VTTY_NUM_TX_URBS; i++) {
            if (!p->io->tx_urbs[i].in_flight) {
                slot = &p->io->tx_urbs[i];
                break;
            }
        }
        if (!slot) break;

        size_t want = p->io->tx_ring.len;
        if (want > USB_BULK_BUF_SIZE) want = USB_BULK_BUF_SIZE;

        size_t copied = 0U;
        while (copied < want) {
            const uint8_t *ptr = NULL;
            size_t contig = vtty_ring_peek(&p->io->tx_ring, &ptr);
            if (contig == 0U) break;
            size_t take = want - copied;
            if (take > contig) take = contig;
            memcpy(slot->buf + copied, ptr, take);
            vtty_ring_consume(&p->io->tx_ring, take);
            copied += take;
        }
        if (copied == 0U) break;

        slot->is_tx = true;
        slot->submitted_len = copied;
        int rc = d->backend.submit_tx(d->backend.ctx, p->dev_ctx,
                                      p->dev_cfg.bulk_out_ep, slot->buf, copied, slot);
        if (rc == 0) {
            slot->in_flight = true;
            p->tx_inflight_count++;
            p->tx_inflight_bytes += copied;
        } else {
            if (is_usb_fatal_err(rc)) {
                vtty_port_teardown_usb(d, p, false);
                return;
            }
            break;
        }
    }
}

static void vtty_client_flush_to_socket(struct vtty_client *c) {
    while (c->rx_ring.len > 0U) {
        const uint8_t *ptr = NULL;
        size_t contig = vtty_ring_peek(&c->rx_ring, &ptr);
        if (contig == 0U) break;
        ssize_t n = send(c->fd, ptr, contig, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (n > 0) {
            vtty_ring_consume(&c->rx_ring, (size_t)n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            break; /* EAGAIN or error (handled by poll loop) */
        }
    }
}

static void vtty_port_deliver_rx(struct vtty_port *p, const uint8_t *data, size_t len) {
    if (len == 0U) return;
    for (size_t i = 0U; i < p->num_clients; i++) {
        struct vtty_client *c = p->clients[i];
        size_t offset = 0U;
        if (c->rx_ring.len == 0U) {
            ssize_t n = send(c->fd, data, len, MSG_DONTWAIT | MSG_NOSIGNAL);
            if (n > 0) offset = (size_t)n;
        }
        if (offset < len) {
            size_t rem = len - offset;
            if (rem > c->rx_ring.cap - c->rx_ring.len) {
                /* Drop oldest buffered bytes on overflow (TTY flip-buffer semantics) */
                size_t drop = rem - (c->rx_ring.cap - c->rx_ring.len);
                vtty_ring_consume(&c->rx_ring, drop);
            }
            (void)vtty_ring_push(&c->rx_ring, data + offset, rem);
        }
    }
}

static void vtty_client_drain_tx_to_port(
        struct vtty_daemon *d,
        struct vtty_port *p,
        struct vtty_client *c,
        bool *peer_eof_out) {
    if (peer_eof_out) *peer_eof_out = false;
    if (!p->usb_open || !p->io) return;

    uint8_t buf[4096];
    for (;;) {
        size_t space = p->io->tx_ring.cap - p->io->tx_ring.len;
        if (c->writable && space == 0U) {
            vtty_port_pump_tx(d, p);
            space = p->io->tx_ring.cap - p->io->tx_ring.len;
            if (space == 0U) break;
        }
        size_t to_read = sizeof(buf);
        if (c->writable && to_read > space) to_read = space;

        ssize_t n = recv(c->fd, buf, to_read, MSG_DONTWAIT);
        if (n > 0) {
            if (c->writable) {
                (void)vtty_ring_push(&p->io->tx_ring, buf, (size_t)n);
            }
        } else if (n == 0) {
            if (peer_eof_out) *peer_eof_out = true;
            break;
        } else {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            if (peer_eof_out) *peer_eof_out = true;
            break;
        }
    }
    vtty_port_pump_tx(d, p);
}

static int vtty_port_lazy_claim(struct vtty_daemon *d, struct vtty_port *p) {
    if (p->usb_open) return 0;

    void *dev_ctx = NULL;
    int poll_fd = -1;
    short poll_events = 0;
    int rc = d->backend.open_dev(d->backend.ctx, p->bus, p->dev, &p->dev_cfg,
                                 &dev_ctx, &poll_fd, &poll_events);
    if (rc < 0) return rc;

    struct vtty_port_io *io = (struct vtty_port_io *)calloc(1U, sizeof(*io));
    if (!io) {
        d->backend.close_dev(d->backend.ctx, dev_ctx);
        return -ENOMEM;
    }
    io->tx_ring.buf = io->tx_storage;
    io->tx_ring.cap = sizeof(io->tx_storage);

    memset(&p->serial, 0, sizeof(p->serial));
    d->backend.fill_transport(d->backend.ctx, dev_ctx, &p->serial.transport);
    p->serial.dev = p->dev_cfg;
    p->serial.line.baud = 115200U;
    p->serial.line.data_bits = 8U;
    p->serial.line.parity = PARITY_NONE;
    p->serial.line.stop_bits = STOP_1;
    p->serial.line.dtr = true;
    p->serial.line.rts = true;
    pthread_mutex_init(&p->serial.io_mu, NULL);

    rc = serial_init_device(&p->serial);
    if (rc < 0) {
        pthread_mutex_destroy(&p->serial.io_mu);
        free(io);
        d->backend.close_dev(d->backend.ctx, dev_ctx);
        return rc;
    }

    p->dev_ctx = dev_ctx;
    p->poll_fd = poll_fd;
    p->poll_events = poll_events;
    p->io = io;
    p->tx_inflight_count = 0U;
    p->tx_inflight_bytes = 0U;
    p->usb_open = true;
    vtty_init_default_termios(&p->tio);

    vtty_port_submit_rx_urbs(d, p);
    return 0;
}

static void vtty_port_release_usb(struct vtty_daemon *d, struct vtty_port *p, bool hw_alive) {
    if (!p->usb_open) return;

    if (d->backend.discard_all) {
        (void)d->backend.discard_all(d->backend.ctx, p->dev_ctx);
    }
    if (hw_alive && (p->tio.c_cflag & VTTY_HUPCL) != 0U) {
        (void)serial_set_modem_ctrl(&p->serial, false, false);
    }
    serial_close_device(&p->serial);
    pthread_mutex_destroy(&p->serial.io_mu);
    d->backend.close_dev(d->backend.ctx, p->dev_ctx);

    free(p->io);
    p->io = NULL;
    p->dev_ctx = NULL;
    p->poll_fd = -1;
    p->poll_events = 0;
    p->tx_inflight_count = 0U;
    p->tx_inflight_bytes = 0U;
    p->usb_open = false;
}

static void vtty_port_disconnect_all_clients(struct vtty_daemon *d, struct vtty_port *p) {
    for (size_t i = 0U; i < p->num_clients; i++) {
        struct vtty_client *c = p->clients[i];
        close(c->fd);
        free(c);
    }
    p->num_clients = 0U;
    p->exclusive = false;
    p->excl_cookie = 0ULL;
    vtty_abort_port_ctl_waiters(d, p, -ENODEV);
}

static void vtty_port_teardown_usb(struct vtty_daemon *d, struct vtty_port *p, bool hw_alive) {
    vtty_port_disconnect_all_clients(d, p);
    vtty_port_release_usb(d, p, hw_alive);
}

static void vtty_remove_client(struct vtty_daemon *d, struct vtty_port *p, size_t idx) {
    struct vtty_client *c = p->clients[idx];
    uint64_t cookie = c->cookie;
    bool had_flock = (c->flock_mode != 0U);

    close(c->fd);
    free(c);
    for (size_t j = idx + 1U; j < p->num_clients; j++) {
        p->clients[j - 1U] = p->clients[j];
    }
    p->num_clients--;

    if (p->exclusive && p->excl_cookie == cookie) {
        p->exclusive = false;
        p->excl_cookie = 0ULL;
    }

    /* Abort any pending ctl RPCs belonging to this closed client cookie */
    for (size_t i = 0U; i < d->num_ctls; i++) {
        struct vtty_ctl_conn *cc = &d->ctls[i];
        if (cc->pend != PEND_NONE && cc->req.kind == p->kind &&
            cc->req.port_idx == p->idx && cc->req.cookie == cookie) {
            vtty_send_ctl_resp(cc->fd, -EIO, NULL, 0U);
            cc->pend = PEND_NONE;
        }
    }

    if (had_flock && p->num_clients > 0U) {
        vtty_wake_flock_waiters(d, p);
    }

    if (p->num_clients == 0U) {
        p->exclusive = false;
        p->excl_cookie = 0ULL;
        vtty_port_release_usb(d, p, true);
    }
}

/* Reap completed async URBs for an open port */
static void vtty_port_reap_urbs(struct vtty_daemon *d, struct vtty_port *p) {
    if (!p->usb_open || !p->io) return;

    uint8_t stripped[USB_BULK_BUF_SIZE];
    for (;;) {
        void *tag = NULL;
        int status = 0;
        size_t actual_len = 0U;
        int rc = d->backend.reap_urb(d->backend.ctx, p->dev_ctx, &tag, &status, &actual_len);
        if (rc == 0) break;
        if (rc < 0) {
            if (is_usb_fatal_err(rc)) {
                vtty_port_teardown_usb(d, p, false);
            }
            break;
        }

        struct vtty_urb_slot *u = (struct vtty_urb_slot *)tag;
        if (!u) continue;
        u->in_flight = false;

        if (u->is_tx) {
            if (p->tx_inflight_count > 0U) p->tx_inflight_count--;
            if (p->tx_inflight_bytes >= u->submitted_len) {
                p->tx_inflight_bytes -= u->submitted_len;
            } else {
                p->tx_inflight_bytes = 0U;
            }

            if (status == -EPIPE && p->serial.transport.clear_halt) {
                (void)p->serial.transport.clear_halt(p->serial.transport.ctx, p->dev_cfg.bulk_out_ep);
            } else if (status != 0 && status != -ENOENT && status != -ECONNRESET &&
                       is_usb_fatal_err(status)) {
                vtty_port_teardown_usb(d, p, false);
                return;
            }

            vtty_port_pump_tx(d, p);
            if (!p->usb_open) return;
            if (p->io->tx_ring.len == 0U && p->tx_inflight_count == 0U) {
                vtty_complete_drain_waiters(d, p);
            }
        } else {
            /* RX URB */
            if (status == 0 && actual_len > 0U) {
                if (actual_len > sizeof(u->buf)) actual_len = sizeof(u->buf);
                if (p->dev_cfg.driver == DRV_FTDI) {
                    size_t slen = ftdi_strip_status_headers(u->buf, actual_len,
                                                            p->dev_cfg.bulk_in_mps,
                                                            stripped, sizeof(stripped));
                    if (slen > 0U) {
                        vtty_port_deliver_rx(p, stripped, slen);
                    }
                } else {
                    vtty_port_deliver_rx(p, u->buf, actual_len);
                }
            } else if (status == -EPIPE && p->serial.transport.clear_halt) {
                (void)p->serial.transport.clear_halt(p->serial.transport.ctx, p->dev_cfg.bulk_in_ep);
            } else if (status != 0 && status != -ENOENT && status != -ECONNRESET &&
                       status != -ETIMEDOUT && status != -EOVERFLOW && status != -EILSEQ &&
                       is_usb_fatal_err(status)) {
                vtty_port_teardown_usb(d, p, false);
                return;
            }

            /* Resubmit RX URB if port is still open and not cancelled */
            if (p->usb_open && status != -ENOENT && status != -ECONNRESET) {
                size_t rlen = vtty_rx_urb_len(p);
                u->submitted_len = rlen;
                int s_rc = d->backend.submit_rx(d->backend.ctx, p->dev_ctx,
                                                p->dev_cfg.bulk_in_ep, u->buf, rlen, u);
                if (s_rc == 0) {
                    u->in_flight = true;
                } else if (is_usb_fatal_err(s_rc)) {
                    vtty_port_teardown_usb(d, p, false);
                    return;
                }
            }
        }
    }
}

/* Apply termios/termios2 to port and USB hardware */
static int vtty_apply_termios(
        struct vtty_port *p,
        const struct vtty_termios2 *in_tio,
        bool is_termios2) {
    struct vtty_termios2 next = *in_tio;
    uint32_t cbaud = next.c_cflag & VTTY_CBAUD;
    uint32_t baud = 0U;
    bool hangup_b0 = false;

    if (is_termios2 && cbaud == VTTY_BOTHER) {
        if (next.c_ospeed == 0U && next.c_ispeed == 0U) {
            hangup_b0 = true;
        } else {
            baud = (next.c_ospeed != 0U) ? next.c_ospeed : next.c_ispeed;
        }
    } else if (!is_termios2 && cbaud == VTTY_BOTHER) {
        /* Preserve previously configured custom speed from TCSETS2 */
        baud = p->tio.c_ospeed ? p->tio.c_ospeed : p->serial.line.baud;
    } else if (cbaud == 0U) {
        hangup_b0 = true;
    } else {
        baud = vtty_cbaud_to_rate(cbaud);
        if (baud == 0U) baud = p->serial.line.baud;
    }

    if (hangup_b0) {
        next.c_ispeed = 0U;
        next.c_ospeed = 0U;
        p->tio = next;
        return serial_set_modem_ctrl(&p->serial, false, false);
    }

    if (baud < 50U) baud = 50U;
    if (baud > 12000000U) baud = 12000000U;

    struct serial_line_cfg lcfg = p->serial.line;
    lcfg.baud = baud;

    switch (next.c_cflag & VTTY_CSIZE) {
        case VTTY_CS5: lcfg.data_bits = 5U; break;
        case VTTY_CS6: lcfg.data_bits = 6U; break;
        case VTTY_CS7: lcfg.data_bits = 7U; break;
        case VTTY_CS8:
        default:       lcfg.data_bits = 8U; break;
    }
    lcfg.stop_bits = (next.c_cflag & VTTY_CSTOPB) ? STOP_2 : STOP_1;
    if ((next.c_cflag & VTTY_PARENB) == 0U) {
        lcfg.parity = PARITY_NONE;
    } else if ((next.c_cflag & VTTY_CMSPAR) != 0U) {
        lcfg.parity = (next.c_cflag & VTTY_PARODD) ? PARITY_MARK : PARITY_SPACE;
    } else {
        lcfg.parity = (next.c_cflag & VTTY_PARODD) ? PARITY_ODD : PARITY_EVEN;
    }

    next.c_ispeed = baud;
    next.c_ospeed = baud;
    if (!is_termios2) {
        uint32_t mapped = vtty_rate_to_cbaud(baud);
        next.c_cflag = (next.c_cflag & ~VTTY_CBAUD) | mapped;
    }

    int rc = serial_set_line_coding(&p->serial, &lcfg);
    if (rc < 0) return rc;
    p->tio = next;
    return 0;
}

static void vtty_flush_rx_buffers(struct vtty_port *p, struct vtty_client *c) {
    (void)serial_purge(&p->serial, SERIAL_PURGE_RX);
    if (c) {
        vtty_ring_clear(&c->rx_ring);
    }
}

static void vtty_flush_tx_buffers(struct vtty_port *p, struct vtty_client *c) {
    (void)serial_purge(&p->serial, SERIAL_PURGE_TX);
    if (p->io) {
        vtty_ring_clear(&p->io->tx_ring);
    }
    if (c) {
        uint8_t discard[1024];
        for (;;) {
            ssize_t n = recv(c->fd, discard, sizeof(discard), MSG_DONTWAIT);
            if (n <= 0) break;
        }
    }
}

static bool vtty_can_grant_flock(const struct vtty_port *p, const struct vtty_client *c, uint8_t req_mode) {
    for (size_t i = 0U; i < p->num_clients; i++) {
        const struct vtty_client *other = p->clients[i];
        if (other == c || other->flock_mode == 0U) continue;
        if (req_mode == VTTY_LOCK_EX) return false;
        if (req_mode == VTTY_LOCK_SH && other->flock_mode == VTTY_LOCK_EX) return false;
    }
    return true;
}

static void vtty_wake_flock_waiters(struct vtty_daemon *d, struct vtty_port *p) {
    for (size_t i = 0U; i < d->num_ctls; i++) {
        struct vtty_ctl_conn *cc = &d->ctls[i];
        if (cc->pend != PEND_FLOCK || cc->req.kind != p->kind || cc->req.port_idx != p->idx) {
            continue;
        }
        struct vtty_client *c = vtty_find_client(p, cc->req.cookie);
        if (!c) {
            vtty_send_ctl_resp(cc->fd, -EIO, NULL, 0U);
            cc->pend = PEND_NONE;
            continue;
        }
        uint8_t mode = (uint8_t)(cc->req.raw_arg & (VTTY_LOCK_SH | VTTY_LOCK_EX));
        if (vtty_can_grant_flock(p, c, mode)) {
            c->flock_mode = mode;
            vtty_send_ctl_resp(cc->fd, 0, NULL, 0U);
            cc->pend = PEND_NONE;
        }
    }
}

static void vtty_abort_port_ctl_waiters(struct vtty_daemon *d, const struct vtty_port *p, int32_t err) {
    for (size_t i = 0U; i < d->num_ctls; i++) {
        struct vtty_ctl_conn *cc = &d->ctls[i];
        if (cc->pend != PEND_NONE && cc->req.kind == p->kind && cc->req.port_idx == p->idx) {
            vtty_send_ctl_resp(cc->fd, err, NULL, 0U);
            cc->pend = PEND_NONE;
        }
    }
}

static void vtty_finish_drain_op(struct vtty_port *p, struct vtty_ctl_conn *cc) {
    struct vtty_client *c = vtty_find_client(p, cc->req.cookie);
    uint32_t cmd = cc->req.cmd;
    int32_t rc = 0;

    if (cmd == VTTY_TCSETSW || cmd == VTTY_TCSETSF) {
        struct vtty_termios2 t2 = p->tio;
        memcpy(&t2, cc->in_payload, sizeof(struct vtty_termios));
        rc = vtty_apply_termios(p, &t2, false);
        if (rc == 0 && cmd == VTTY_TCSETSF) {
            vtty_flush_rx_buffers(p, c);
        }
    } else if (cmd == VTTY_TCSETSW2 || cmd == VTTY_TCSETSF2) {
        struct vtty_termios2 t2;
        memcpy(&t2, cc->in_payload, sizeof(struct vtty_termios2));
        rc = vtty_apply_termios(p, &t2, true);
        if (rc == 0 && cmd == VTTY_TCSETSF2) {
            vtty_flush_rx_buffers(p, c);
        }
    }
    vtty_send_ctl_resp(cc->fd, rc, NULL, 0U);
    cc->pend = PEND_NONE;
}

static void vtty_complete_drain_waiters(struct vtty_daemon *d, struct vtty_port *p) {
    for (size_t i = 0U; i < d->num_ctls; i++) {
        struct vtty_ctl_conn *cc = &d->ctls[i];
        if (cc->pend == PEND_DRAIN && cc->req.kind == p->kind && cc->req.port_idx == p->idx) {
            struct vtty_client *c = vtty_find_client(p, cc->req.cookie);
            if (c && c->writable) {
                vtty_client_drain_tx_to_port(d, p, c, NULL);
                if (!p->usb_open) return;
                if (p->io->tx_ring.len > 0U || p->tx_inflight_count > 0U) {
                    continue;
                }
            }
            vtty_finish_drain_op(p, cc);
        }
    }
}

static void vtty_handle_ctl_request(
        struct vtty_daemon *d,
        struct vtty_ctl_conn *cc,
        const struct vtty_ctl_req *req,
        const uint8_t *in_payload) {
    uint32_t exp_in = 0U, exp_out = 0U;
    enum vtty_ioctl_mode mode = vtty_classify_ioctl(req->cmd, &exp_in, &exp_out);
    if (mode == VTTY_IOCTL_UNSUPPORTED) {
        vtty_send_ctl_resp(cc->fd, -ENOTTY, NULL, 0U);
        return;
    }
    if (req->in_len < exp_in || req->out_cap < exp_out) {
        vtty_send_ctl_resp(cc->fd, -EINVAL, NULL, 0U);
        return;
    }

    struct vtty_port *p = vtty_get_port(d, req->kind, req->port_idx);
    if (!p || p->state != SLOT_ACTIVE || !p->usb_open) {
        vtty_send_ctl_resp(cc->fd, -ENODEV, NULL, 0U);
        return;
    }
    struct vtty_client *c = vtty_find_client(p, req->cookie);
    if (!c) {
        vtty_send_ctl_resp(cc->fd, -ENODEV, NULL, 0U);
        return;
    }

    switch (req->cmd) {
        case VTTY_TCGETS: {
            struct vtty_termios t1;
            memcpy(&t1, &p->tio, sizeof(t1));
            vtty_send_ctl_resp(cc->fd, 0, &t1, (uint32_t)sizeof(t1));
            return;
        }
        case VTTY_TCGETS2: {
            vtty_send_ctl_resp(cc->fd, 0, &p->tio, (uint32_t)sizeof(p->tio));
            return;
        }
        case VTTY_TCSETS: {
            struct vtty_termios2 t2 = p->tio;
            memcpy(&t2, in_payload, sizeof(struct vtty_termios));
            int rc = vtty_apply_termios(p, &t2, false);
            vtty_send_ctl_resp(cc->fd, rc, NULL, 0U);
            return;
        }
        case VTTY_TCSETS2: {
            struct vtty_termios2 t2;
            memcpy(&t2, in_payload, sizeof(t2));
            int rc = vtty_apply_termios(p, &t2, true);
            vtty_send_ctl_resp(cc->fd, rc, NULL, 0U);
            return;
        }
        case VTTY_TCSETSW:
        case VTTY_TCSETSF:
        case VTTY_TCSETSW2:
        case VTTY_TCSETSF2: {
            vtty_client_drain_tx_to_port(d, p, c, NULL);
            if (!p->usb_open) {
                vtty_send_ctl_resp(cc->fd, -ENODEV, NULL, 0U);
                return;
            }
            cc->req = *req;
            if (req->in_len > 0U) memcpy(cc->in_payload, in_payload, req->in_len);
            if (p->io->tx_ring.len == 0U && p->tx_inflight_count == 0U) {
                vtty_finish_drain_op(p, cc);
            } else {
                cc->pend = PEND_DRAIN;
                cc->deadline_ms = vtty_now_ms() + VTTY_DRAIN_TIMEOUT_MS;
            }
            return;
        }
        case VTTY_TIOCMGET: {
            uint32_t bits = 0U;
            if (p->serial.line.dtr) bits |= VTTY_TIOCM_DTR;
            if (p->serial.line.rts) bits |= VTTY_TIOCM_RTS;
            if (d->backend.get_modem_status) {
                uint32_t hw_bits = 0U;
                if (d->backend.get_modem_status(d->backend.ctx, p->dev_ctx, &hw_bits) == 0) {
                    bits |= (hw_bits & (VTTY_TIOCM_CTS | VTTY_TIOCM_DSR |
                                        VTTY_TIOCM_CAR | VTTY_TIOCM_RNG));
                }
            }
            int32_t val = (int32_t)bits;
            vtty_send_ctl_resp(cc->fd, 0, &val, 4U);
            return;
        }
        case VTTY_TIOCMBIS:
        case VTTY_TIOCMBIC:
        case VTTY_TIOCMSET: {
            uint32_t mask = 0U;
            memcpy(&mask, in_payload, sizeof(mask));
            bool new_dtr = p->serial.line.dtr;
            bool new_rts = p->serial.line.rts;
            if (req->cmd == VTTY_TIOCMBIS) {
                if (mask & VTTY_TIOCM_DTR) new_dtr = true;
                if (mask & VTTY_TIOCM_RTS) new_rts = true;
            } else if (req->cmd == VTTY_TIOCMBIC) {
                if (mask & VTTY_TIOCM_DTR) new_dtr = false;
                if (mask & VTTY_TIOCM_RTS) new_rts = false;
            } else {
                new_dtr = (mask & VTTY_TIOCM_DTR) != 0U;
                new_rts = (mask & VTTY_TIOCM_RTS) != 0U;
            }
            int rc = serial_set_modem_ctrl(&p->serial, new_dtr, new_rts);
            vtty_send_ctl_resp(cc->fd, rc, NULL, 0U);
            return;
        }
        case VTTY_TCFLSH: {
            if (req->raw_arg == VTTY_TCIFLUSH) {
                vtty_flush_rx_buffers(p, c);
            } else if (req->raw_arg == VTTY_TCOFLUSH) {
                vtty_flush_tx_buffers(p, c);
            } else if (req->raw_arg == VTTY_TCIOFLUSH) {
                vtty_flush_rx_buffers(p, c);
                vtty_flush_tx_buffers(p, c);
            } else {
                vtty_send_ctl_resp(cc->fd, -EINVAL, NULL, 0U);
                return;
            }
            vtty_send_ctl_resp(cc->fd, 0, NULL, 0U);
            return;
        }
        case VTTY_TCSBRK: {
            if (req->raw_arg != 0ULL) {
                /* tcdrain(fd): pull client socket -> USB bulk OUT & wait for in-flight completion */
                vtty_client_drain_tx_to_port(d, p, c, NULL);
                if (!p->usb_open) {
                    vtty_send_ctl_resp(cc->fd, -ENODEV, NULL, 0U);
                    return;
                }
                if (p->io->tx_ring.len == 0U && p->tx_inflight_count == 0U) {
                    vtty_send_ctl_resp(cc->fd, 0, NULL, 0U);
                } else {
                    cc->req = *req;
                    cc->pend = PEND_DRAIN;
                    cc->deadline_ms = vtty_now_ms() + VTTY_DRAIN_TIMEOUT_MS;
                }
            } else {
                /* Timed 250ms hardware break */
                int rc = serial_set_break(&p->serial, true);
                if (rc < 0) {
                    vtty_send_ctl_resp(cc->fd, rc, NULL, 0U);
                } else {
                    cc->req = *req;
                    cc->pend = PEND_BREAK;
                    cc->deadline_ms = vtty_now_ms() + VTTY_BREAK_DURATION_MS;
                }
            }
            return;
        }
        case VTTY_TIOCSBRK: {
            int rc = serial_set_break(&p->serial, true);
            vtty_send_ctl_resp(cc->fd, rc, NULL, 0U);
            return;
        }
        case VTTY_TIOCCBRK: {
            int rc = serial_set_break(&p->serial, false);
            vtty_send_ctl_resp(cc->fd, rc, NULL, 0U);
            return;
        }
        case VTTY_TIOCOUTQ: {
            vtty_client_drain_tx_to_port(d, p, c, NULL);
            if (!p->usb_open || !p->io) {
                vtty_send_ctl_resp(cc->fd, -ENODEV, NULL, 0U);
                return;
            }
            size_t pending = p->io->tx_ring.len + p->tx_inflight_bytes;
            int sock_unread = 0;
            if (c->writable && ioctl(c->fd, FIONREAD, &sock_unread) == 0 && sock_unread > 0) {
                pending += (size_t)sock_unread;
            }
            int32_t outq = (pending > (size_t)INT32_MAX) ? INT32_MAX : (int32_t)pending;
            vtty_send_ctl_resp(cc->fd, 0, &outq, 4U);
            return;
        }
        case VTTY_TIOCEXCL: {
            if (p->exclusive && p->excl_cookie != req->cookie) {
                vtty_send_ctl_resp(cc->fd, -EBUSY, NULL, 0U);
                return;
            }
            p->exclusive = true;
            p->excl_cookie = req->cookie;
            vtty_send_ctl_resp(cc->fd, 0, NULL, 0U);
            return;
        }
        case VTTY_TIOCNXCL: {
            if (p->exclusive && p->excl_cookie != req->cookie &&
                vtty_find_client(p, p->excl_cookie) != NULL) {
                vtty_send_ctl_resp(cc->fd, -EPERM, NULL, 0U);
                return;
            }
            p->exclusive = false;
            p->excl_cookie = 0ULL;
            vtty_send_ctl_resp(cc->fd, 0, NULL, 0U);
            return;
        }
        case VTTY_CMD_FLOCK: {
            uint64_t op = req->raw_arg;
            if ((op & ~(uint64_t)(VTTY_LOCK_SH | VTTY_LOCK_EX | VTTY_LOCK_NB | VTTY_LOCK_UN)) != 0ULL) {
                vtty_send_ctl_resp(cc->fd, -EINVAL, NULL, 0U);
                return;
            }
            uint8_t base = (uint8_t)(op & (VTTY_LOCK_SH | VTTY_LOCK_EX | VTTY_LOCK_UN));
            bool nonblock = (op & VTTY_LOCK_NB) != 0ULL;
            if (base != VTTY_LOCK_SH && base != VTTY_LOCK_EX && base != VTTY_LOCK_UN) {
                vtty_send_ctl_resp(cc->fd, -EINVAL, NULL, 0U);
                return;
            }
            if (base == VTTY_LOCK_UN) {
                c->flock_mode = 0U;
                vtty_send_ctl_resp(cc->fd, 0, NULL, 0U);
                vtty_wake_flock_waiters(d, p);
                return;
            }
            if (vtty_can_grant_flock(p, c, base)) {
                c->flock_mode = base;
                vtty_send_ctl_resp(cc->fd, 0, NULL, 0U);
                return;
            }
            if (nonblock) {
                vtty_send_ctl_resp(cc->fd, -EWOULDBLOCK, NULL, 0U);
                return;
            }
            cc->req = *req;
            cc->pend = PEND_FLOCK;
            cc->deadline_ms = vtty_now_ms() + VTTY_CTL_TIMEOUT_MS;
            return;
        }
        default:
            vtty_send_ctl_resp(cc->fd, -ENOTTY, NULL, 0U);
            return;
    }
}

static void vtty_close_ctl_conn(struct vtty_daemon *d, size_t idx) {
    close(d->ctls[idx].fd);
    for (size_t j = idx + 1U; j < d->num_ctls; j++) {
        d->ctls[j - 1U] = d->ctls[j];
    }
    d->num_ctls--;
}

static void vtty_accept_ctl(struct vtty_daemon *d) {
    for (;;) {
        int cfd = accept(d->ctl_listen_fd, NULL, NULL);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            break;
        }
        int fl = fcntl(cfd, F_GETFL);
        if (fl >= 0) (void)fcntl(cfd, F_SETFL, fl | O_NONBLOCK);
        int fdfl = fcntl(cfd, F_GETFD);
        if (fdfl >= 0) (void)fcntl(cfd, F_SETFD, fdfl | FD_CLOEXEC);

        if (d->num_ctls >= VTTY_MAX_CTL_CONNS) {
            close(cfd);
            continue;
        }
        struct vtty_ctl_conn *cc = &d->ctls[d->num_ctls++];
        memset(cc, 0, sizeof(*cc));
        cc->fd = cfd;
    }
}

static void vtty_accept_data(struct vtty_daemon *d) {
    for (;;) {
        int cfd = accept(d->data_listen_fd, NULL, NULL);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            break;
        }
        int fdfl = fcntl(cfd, F_GETFD);
        if (fdfl >= 0) (void)fcntl(cfd, F_SETFD, fdfl | FD_CLOEXEC);

        struct sockaddr_un peer;
        socklen_t peer_len = sizeof(peer);
        memset(&peer, 0, sizeof(peer));
        uint8_t kind = 0U, port_idx = 0U;
        bool writable = false;
        uint64_t cookie = 0ULL;

        if (getpeername(cfd, (struct sockaddr *)&peer, &peer_len) != 0 ||
            !vtty_parse_peer_addr(&peer, peer_len, &kind, &port_idx, &writable, &cookie)) {
            vtty_send_open_ack(cfd, -EINVAL);
            close(cfd);
            continue;
        }

        struct vtty_port *p = vtty_get_port(d, kind, port_idx);
        if (!p || p->state != SLOT_ACTIVE) {
            vtty_send_open_ack(cfd, -ENODEV);
            close(cfd);
            continue;
        }
        if (p->exclusive) {
            vtty_send_open_ack(cfd, -EBUSY);
            close(cfd);
            continue;
        }
        if (p->num_clients >= VTTY_MAX_CLIENTS_PORT) {
            vtty_send_open_ack(cfd, -EMFILE);
            close(cfd);
            continue;
        }
        if (vtty_find_client(p, cookie) != NULL) {
            vtty_send_open_ack(cfd, -EBUSY);
            close(cfd);
            continue;
        }

        int rc = vtty_port_lazy_claim(d, p);
        if (rc < 0) {
            vtty_send_open_ack(cfd, rc);
            close(cfd);
            continue;
        }

        struct vtty_client *c = (struct vtty_client *)calloc(1U, sizeof(*c));
        if (!c) {
            if (p->num_clients == 0U) vtty_port_release_usb(d, p, true);
            vtty_send_open_ack(cfd, -ENOMEM);
            close(cfd);
            continue;
        }
        c->fd = cfd;
        c->cookie = cookie;
        c->writable = writable;
        c->rx_ring.buf = c->rx_storage;
        c->rx_ring.cap = sizeof(c->rx_storage);

        /* Write synchronous 8-byte open_ack BEFORE enabling non-blocking data stream */
        vtty_send_open_ack(cfd, 0);
        int fl = fcntl(cfd, F_GETFL);
        if (fl >= 0) (void)fcntl(cfd, F_SETFL, fl | O_NONBLOCK);
        p->clients[p->num_clients++] = c;
    }
}

/* Sysfs discovery snapshot entry */
struct vtty_discovered_port {
    uint8_t  kind;
    uint16_t bus;
    uint16_t dev;
    uint8_t  config_value;
    struct usb_serial_device_cfg cfg;
    char     sysfs_node[32];
    char     serial_str[128];
    char     manufacturer[128];
    char     product[128];
    bool     matched;
};

static int vtty_cmp_discovered(const void *a, const void *b) {
    const struct vtty_discovered_port *pa = (const struct vtty_discovered_port *)a;
    const struct vtty_discovered_port *pb = (const struct vtty_discovered_port *)b;
    if (pa->bus != pb->bus) return (pa->bus < pb->bus) ? -1 : 1;
    if (pa->dev != pb->dev) return (pa->dev < pb->dev) ? -1 : 1;
    if (pa->cfg.ctrl_iface != pb->cfg.ctrl_iface) {
        return (pa->cfg.ctrl_iface < pb->cfg.ctrl_iface) ? -1 : 1;
    }
    return 0;
}

static void vtty_rescan_sysfs(struct vtty_daemon *d, uint64_t now_ms) {
    /* 1. Expire stale grace reservations */
    for (size_t i = 0U; i < VTTY_TOTAL_SLOTS; i++) {
        if (d->ports[i].state == SLOT_RESERVED &&
            now_ms >= d->ports[i].unplugged_ms &&
            (now_ms - d->ports[i].unplugged_ms) >= d->grace_ms) {
            d->ports[i].state = SLOT_FREE;
        }
    }

    /* 2. Scan <sysUsbDir> reading only sysfs metadata + raw descriptors (zero usbfs opens!) */
    struct vtty_discovered_port found[VTTY_TOTAL_SLOTS];
    size_t num_found = 0U;
    uint8_t desc_buf[USB_MAX_DESC_BYTES];

    DIR *dir = opendir(d->sys_usb_dir);
    if (dir) {
        struct dirent *ent;
        while ((ent = readdir(dir)) != NULL && num_found < VTTY_TOTAL_SLOTS) {
            const char *name = ent->d_name;
            if (name[0] == '.' || strchr(name, ':') != NULL || strncmp(name, "usb", 3) == 0) {
                continue;
            }
            char dev_dir[PATH_MAX];
            if (vtty_join2(dev_dir, sizeof(dev_dir), d->sys_usb_dir, name) != 0) continue;

            ssize_t dlen = vtty_read_sysfs_bin(dev_dir, "descriptors", desc_buf, sizeof(desc_buf));
            if (dlen < 18) continue;

            struct usb_parsed_desc parsed;
            if (usb_parse_descriptors(desc_buf, (size_t)dlen, &parsed) != 0) continue;

            uint16_t bus = 0U, dev = 0U;
            char txt[128];
            uint32_t tmp_u32 = 0U;
            bool has_bus = vtty_read_sysfs_text(dev_dir, "busnum", txt, sizeof(txt)) &&
                           parse_u32_range(txt, 1U, VUSB_MAX_BUS, &tmp_u32);
            if (has_bus) bus = (uint16_t)tmp_u32;
            bool has_dev = vtty_read_sysfs_text(dev_dir, "devnum", txt, sizeof(txt)) &&
                           parse_u32_range(txt, 1U, VUSB_MAX_DEV, &tmp_u32);
            if (has_dev) dev = (uint16_t)tmp_u32;

            if (!has_bus || !has_dev) {
                if (!vtty_parse_bus_dev_dirname(name, &bus, &dev)) continue;
            }

            uint16_t vid_ov = parsed.vid, pid_ov = parsed.pid;
            if (vtty_read_sysfs_text(dev_dir, "idVendor", txt, sizeof(txt))) {
                (void)vtty_parse_hex16(txt, &vid_ov);
            }
            if (vtty_read_sysfs_text(dev_dir, "idProduct", txt, sizeof(txt))) {
                (void)vtty_parse_hex16(txt, &pid_ov);
            }
            parsed.vid = vid_ov;
            parsed.pid = pid_ov;

            uint8_t cfg_val = parsed.config_value ? parsed.config_value : 1U;
            if (vtty_read_sysfs_text(dev_dir, "bConfigurationValue", txt, sizeof(txt)) &&
                parse_u32_range(txt, 1U, 255U, &tmp_u32)) {
                cfg_val = (uint8_t)tmp_u32;
            }

            char serial_str[128] = {0}, mfg_str[128] = {0}, prod_str[128] = {0};
            (void)vtty_read_sysfs_text(dev_dir, "serial", serial_str, sizeof(serial_str));
            (void)vtty_read_sysfs_text(dev_dir, "manufacturer", mfg_str, sizeof(mfg_str));
            (void)vtty_read_sysfs_text(dev_dir, "product", prod_str, sizeof(prod_str));

            struct vtty_probed_port probed[8];
            size_t np = vtty_enumerate_device_ports(&parsed, probed, sizeof(probed) / sizeof(probed[0]));
            for (size_t k = 0U; k < np && num_found < VTTY_TOTAL_SLOTS; k++) {
                struct vtty_discovered_port *fp = &found[num_found++];
                memset(fp, 0, sizeof(*fp));
                fp->kind = probed[k].kind;
                fp->bus = bus;
                fp->dev = dev;
                fp->config_value = cfg_val;
                fp->cfg = probed[k].cfg;
                snprintf(fp->sysfs_node, sizeof(fp->sysfs_node), "%u-%u",
                         (unsigned)bus, (unsigned)dev);
                snprintf(fp->serial_str, sizeof(fp->serial_str), "%s", serial_str);
                snprintf(fp->manufacturer, sizeof(fp->manufacturer), "%s", mfg_str);
                snprintf(fp->product, sizeof(fp->product), "%s", prod_str);
            }
        }
        closedir(dir);
    }

    if (num_found > 1U) {
        qsort(found, num_found, sizeof(found[0]), vtty_cmp_discovered);
    }

    /* 3. Match currently active slots; unplug any active slot that vanished */
    for (size_t i = 0U; i < VTTY_TOTAL_SLOTS; i++) {
        struct vtty_port *p = &d->ports[i];
        if (p->state != SLOT_ACTIVE) continue;

        bool still_present = false;
        for (size_t j = 0U; j < num_found; j++) {
            struct vtty_discovered_port *fp = &found[j];
            if (fp->matched) continue;
            if (fp->kind == p->kind && fp->bus == p->bus && fp->dev == p->dev &&
                fp->cfg.ctrl_iface == p->dev_cfg.ctrl_iface &&
                fp->cfg.vid == p->dev_cfg.vid && fp->cfg.pid == p->dev_cfg.pid) {
                fp->matched = true;
                still_present = true;
                break;
            }
        }
        if (!still_present) {
            /* Unpublish placeholders BEFORE closing client sockets so clients
             * waking on POLLHUP never observe stale /dev or /sys nodes. */
            p->state = SLOT_RESERVED;
            p->unplugged_ms = now_ms;
            vtty_unpublish_port_files(d, p);
            vtty_port_teardown_usb(d, p, false);
        }
    }

    /* 4. Assign slots to newly discovered ports (prefer matching 10s grace reservation) */
    for (size_t j = 0U; j < num_found; j++) {
        struct vtty_discovered_port *fp = &found[j];
        if (fp->matched) continue;

        size_t base = (fp->kind == VTTY_KIND_ACM) ? 0U : VTTY_MAX_PORTS;
        struct vtty_port *chosen = NULL;

        /* 4a. Reserved match by (vid, pid, serial, ctrl_iface) */
        if (fp->serial_str[0] != '\0') {
            for (size_t i = 0U; i < VTTY_MAX_PORTS; i++) {
                struct vtty_port *cand = &d->ports[base + i];
                if (cand->state == SLOT_RESERVED &&
                    cand->dev_cfg.vid == fp->cfg.vid &&
                    cand->dev_cfg.pid == fp->cfg.pid &&
                    cand->dev_cfg.ctrl_iface == fp->cfg.ctrl_iface &&
                    cand->serial_str[0] != '\0' &&
                    strcmp(cand->serial_str, fp->serial_str) == 0) {
                    chosen = cand;
                    break;
                }
            }
        }

        /* 4b. Reserved match by (vid, pid, bus, ctrl_iface) */
        if (!chosen) {
            for (size_t i = 0U; i < VTTY_MAX_PORTS; i++) {
                struct vtty_port *cand = &d->ports[base + i];
                if (cand->state == SLOT_RESERVED &&
                    cand->dev_cfg.vid == fp->cfg.vid &&
                    cand->dev_cfg.pid == fp->cfg.pid &&
                    cand->bus == fp->bus &&
                    cand->dev_cfg.ctrl_iface == fp->cfg.ctrl_iface) {
                    chosen = cand;
                    break;
                }
            }
        }

        /* 4c. Lowest free slot */
        if (!chosen) {
            for (size_t i = 0U; i < VTTY_MAX_PORTS; i++) {
                if (d->ports[base + i].state == SLOT_FREE) {
                    chosen = &d->ports[base + i];
                    break;
                }
            }
        }

        /* 4d. Evict oldest reserved slot if all non-active slots are reserved */
        if (!chosen) {
            for (size_t i = 0U; i < VTTY_MAX_PORTS; i++) {
                struct vtty_port *cand = &d->ports[base + i];
                if (cand->state == SLOT_RESERVED &&
                    (!chosen || cand->unplugged_ms < chosen->unplugged_ms)) {
                    chosen = cand;
                }
            }
        }

        if (!chosen) continue;

        chosen->state = SLOT_ACTIVE;
        chosen->bus = fp->bus;
        chosen->dev = fp->dev;
        chosen->config_value = fp->config_value;
        chosen->dev_cfg = fp->cfg;
        snprintf(chosen->sysfs_node, sizeof(chosen->sysfs_node), "%s", fp->sysfs_node);
        snprintf(chosen->serial_str, sizeof(chosen->serial_str), "%s", fp->serial_str);
        snprintf(chosen->manufacturer, sizeof(chosen->manufacturer), "%s", fp->manufacturer);
        snprintf(chosen->product, sizeof(chosen->product), "%s", fp->product);
        chosen->exclusive = false;
        chosen->excl_cookie = 0ULL;
        chosen->num_clients = 0U;
        chosen->usb_open = false;
        chosen->poll_fd = -1;
        vtty_init_default_termios(&chosen->tio);

        (void)vtty_publish_port_files(d, chosen);
        fp->matched = true;
    }
}

static void vtty_check_timers(struct vtty_daemon *d, uint64_t now_ms) {
    for (size_t i = 0U; i < d->num_ctls; i++) {
        struct vtty_ctl_conn *cc = &d->ctls[i];
        if (cc->pend == PEND_NONE || now_ms < cc->deadline_ms) continue;

        if (cc->pend == PEND_BREAK) {
            struct vtty_port *p = vtty_get_port(d, cc->req.kind, cc->req.port_idx);
            int rc = 0;
            if (p && p->state == SLOT_ACTIVE && p->usb_open) {
                rc = serial_set_break(&p->serial, false);
            } else {
                rc = -ENODEV;
            }
            vtty_send_ctl_resp(cc->fd, rc, NULL, 0U);
            cc->pend = PEND_NONE;
        } else if (cc->pend == PEND_DRAIN) {
            vtty_send_ctl_resp(cc->fd, -ETIMEDOUT, NULL, 0U);
            cc->pend = PEND_NONE;
        } else if (cc->pend == PEND_FLOCK) {
            vtty_send_ctl_resp(cc->fd, -EWOULDBLOCK, NULL, 0U);
            cc->pend = PEND_NONE;
        }
    }
}

enum vtty_pfd_tag {
    PFD_CTL_LISTEN = 0,
    PFD_DATA_LISTEN,
    PFD_UEVENT,
    PFD_USB_PORT,
    PFD_CLIENT,
    PFD_CTL_CONN
};

struct vtty_pfd_meta {
    enum vtty_pfd_tag tag;
    size_t port_slot;
    size_t sub_idx;
    uint64_t cookie;
};

static int run_vtty_daemon(const struct vtty_daemon_opts *opts) {
    if (!opts || !opts->vtty_dir || !opts->vtty_dir[0]) return -EINVAL;

    struct vtty_daemon *d = (struct vtty_daemon *)calloc(1U, sizeof(*d));
    if (!d) return -ENOMEM;

    d->opts = *opts;
    snprintf(d->vtty_dir, sizeof(d->vtty_dir), "%s", opts->vtty_dir);
    snprintf(d->sys_usb_dir, sizeof(d->sys_usb_dir), "%s",
             (opts->sys_usb_dir && opts->sys_usb_dir[0]) ? opts->sys_usb_dir : "/sys/bus/usb/devices");
    snprintf(d->sys_usb_link_base, sizeof(d->sys_usb_link_base), "%s",
             (opts->sys_usb_link_base && opts->sys_usb_link_base[0])
                 ? opts->sys_usb_link_base : "/sys/devices/virtual/usb");
    d->grace_ms = opts->grace_ms ? opts->grace_ms : VTTY_DEFAULT_GRACE_MS;
    d->rescan_ms = opts->rescan_ms ? opts->rescan_ms : VTTY_DEFAULT_RESCAN_MS;
    d->ctl_listen_fd = -1;
    d->data_listen_fd = -1;
    d->uevent_fd = -1;

#ifndef ORONIX_USB_SERIAL_TEST
    struct vtty_usbfs_backend_ctx usbfs_bctx;
    usbfs_bctx.usb_sock_path = opts->usb_sock_path;
#endif
    if (opts->backend) {
        d->backend = *opts->backend;
    } else {
#ifndef ORONIX_USB_SERIAL_TEST
        d->backend.ctx = &usbfs_bctx;
        d->backend.open_dev = vtty_usbfs_open_dev;
        d->backend.close_dev = vtty_usbfs_close_dev;
        d->backend.fill_transport = vtty_usbfs_fill_transport;
        d->backend.submit_rx = vtty_usbfs_submit_rx;
        d->backend.submit_tx = vtty_usbfs_submit_tx;
        d->backend.discard_all = vtty_usbfs_discard_all_cb;
        d->backend.reap_urb = vtty_usbfs_reap_urb;
        d->backend.get_modem_status = NULL;
#else
        free(d);
        return -EINVAL;
#endif
    }

    for (size_t i = 0U; i < VTTY_MAX_PORTS; i++) {
        d->ports[i].kind = VTTY_KIND_ACM;
        d->ports[i].idx = (uint8_t)i;
        d->ports[i].poll_fd = -1;
        d->ports[VTTY_MAX_PORTS + i].kind = VTTY_KIND_USB;
        d->ports[VTTY_MAX_PORTS + i].idx = (uint8_t)i;
        d->ports[VTTY_MAX_PORTS + i].poll_fd = -1;
    }

    int rc = vtty_init_directories(d);
    if (rc < 0) {
        free(d);
        return rc;
    }

    char ctl_path[PATH_MAX], data_path[PATH_MAX];
    if (vtty_join2(ctl_path, sizeof(ctl_path), d->vtty_dir, "ctl") != 0 ||
        vtty_join2(data_path, sizeof(data_path), d->vtty_dir, "data") != 0) {
        vtty_cleanup_directories(d);
        free(d);
        return -ENAMETOOLONG;
    }

    d->ctl_listen_fd = vtty_bind_unix_socket(ctl_path, SOCK_SEQPACKET);
    if (d->ctl_listen_fd < 0) {
        rc = d->ctl_listen_fd;
        vtty_cleanup_directories(d);
        free(d);
        return rc;
    }

    d->data_listen_fd = vtty_bind_unix_socket(data_path, SOCK_STREAM);
    if (d->data_listen_fd < 0) {
        rc = d->data_listen_fd;
        close(d->ctl_listen_fd);
        vtty_cleanup_directories(d);
        free(d);
        return rc;
    }

    uint64_t now = vtty_now_ms();
    d->uevent_fd = vtty_subscribe_uevent(opts->usb_sock_path);
    d->next_uevent_retry_ms = now + VTTY_UEVENT_RETRY_MS;
    vtty_rescan_sysfs(d, now);
    d->next_rescan_ms = now + ((d->uevent_fd >= 0) ? VTTY_UEVENT_RESCAN_MS : d->rescan_ms);

    if (opts->ready_flag) {
        *opts->ready_flag = 1;
    }

    /* Single-threaded poll() event loop */
    const size_t max_pfds = 3U + VTTY_TOTAL_SLOTS + (VTTY_TOTAL_SLOTS * VTTY_MAX_CLIENTS_PORT) + VTTY_MAX_CTL_CONNS;
    struct pollfd *pfds = (struct pollfd *)calloc(max_pfds, sizeof(*pfds));
    struct vtty_pfd_meta *meta = (struct vtty_pfd_meta *)calloc(max_pfds, sizeof(*meta));
    if (!pfds || !meta) {
        free(pfds);
        free(meta);
        rc = -ENOMEM;
        goto shutdown;
    }

    while (!g_stop_signal && !(opts->ext_stop && *opts->ext_stop)) {
        size_t nfds = 0U;

        pfds[nfds].fd = d->ctl_listen_fd;
        pfds[nfds].events = POLLIN;
        meta[nfds++].tag = PFD_CTL_LISTEN;

        pfds[nfds].fd = d->data_listen_fd;
        pfds[nfds].events = POLLIN;
        meta[nfds++].tag = PFD_DATA_LISTEN;

        if (d->uevent_fd >= 0) {
            pfds[nfds].fd = d->uevent_fd;
            pfds[nfds].events = POLLIN;
            meta[nfds++].tag = PFD_UEVENT;
        }

        for (size_t i = 0U; i < VTTY_TOTAL_SLOTS; i++) {
            struct vtty_port *p = &d->ports[i];
            if (p->state != SLOT_ACTIVE) continue;

            if (p->usb_open && p->poll_fd >= 0) {
                pfds[nfds].fd = p->poll_fd;
                pfds[nfds].events = p->poll_events;
                meta[nfds].tag = PFD_USB_PORT;
                meta[nfds].port_slot = i;
                nfds++;
            }

            for (size_t cidx = 0U; cidx < p->num_clients; cidx++) {
                struct vtty_client *c = p->clients[cidx];
                short ev = POLLIN;
                if (c->rx_ring.len > 0U) ev |= POLLOUT;
                pfds[nfds].fd = c->fd;
                pfds[nfds].events = ev;
                meta[nfds].tag = PFD_CLIENT;
                meta[nfds].port_slot = i;
                meta[nfds].cookie = c->cookie;
                nfds++;
            }
        }

        for (size_t i = 0U; i < d->num_ctls; i++) {
            struct vtty_ctl_conn *cc = &d->ctls[i];
            pfds[nfds].fd = cc->fd;
            pfds[nfds].events = (cc->pend == PEND_NONE) ? POLLIN : 0;
            meta[nfds].tag = PFD_CTL_CONN;
            meta[nfds].sub_idx = i;
            nfds++;
        }

        now = vtty_now_ms();
        uint64_t next_wake = d->next_rescan_ms;
        if (d->uevent_fd < 0 && opts->usb_sock_path && opts->usb_sock_path[0] &&
            d->next_uevent_retry_ms < next_wake) {
            next_wake = d->next_uevent_retry_ms;
        }
        for (size_t i = 0U; i < d->num_ctls; i++) {
            if (d->ctls[i].pend != PEND_NONE && d->ctls[i].deadline_ms < next_wake) {
                next_wake = d->ctls[i].deadline_ms;
            }
        }
        int timeout_ms = 50;
        if (next_wake <= now) {
            timeout_ms = 0;
        } else {
            uint64_t diff = next_wake - now;
            if (diff < (uint64_t)timeout_ms) timeout_ms = (int)diff;
            else if (diff > 50ULL) timeout_ms = 50;
        }

        int prc = poll(pfds, (nfds_t)nfds, timeout_ms);
        if (prc < 0) {
            if (errno == EINTR) continue;
            rc = -errno;
            break;
        }

        now = vtty_now_ms();
        bool need_rescan = false;

        if (prc > 0) {
            /* Phase 1: Reap completed USB URBs first so RX/TX/drain progress immediately */
            for (size_t i = 0U; i < nfds; i++) {
                if (pfds[i].revents == 0 || meta[i].tag != PFD_USB_PORT) continue;
                struct vtty_port *p = &d->ports[meta[i].port_slot];
                if (!p->usb_open) continue;
                if (pfds[i].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                    vtty_port_reap_urbs(d, p);
                    if (p->usb_open && (pfds[i].revents & (POLLHUP | POLLNVAL))) {
                        vtty_port_teardown_usb(d, p, false);
                    }
                } else if (pfds[i].revents & p->poll_events) {
                    vtty_port_reap_urbs(d, p);
                }
            }

            /* Phase 2: Client data sockets (read TX / flush RX / detect disconnect) */
            for (size_t i = 0U; i < nfds; i++) {
                if (pfds[i].revents == 0 || meta[i].tag != PFD_CLIENT) continue;
                struct vtty_port *p = &d->ports[meta[i].port_slot];
                if (p->state != SLOT_ACTIVE) continue;

                size_t cidx = p->num_clients;
                for (size_t k = 0U; k < p->num_clients; k++) {
                    if (p->clients[k]->cookie == meta[i].cookie) {
                        cidx = k;
                        break;
                    }
                }
                if (cidx == p->num_clients) continue;
                struct vtty_client *c = p->clients[cidx];

                if (pfds[i].revents & POLLOUT) {
                    vtty_client_flush_to_socket(c);
                }
                bool peer_eof = false;
                if (pfds[i].revents & POLLIN) {
                    vtty_client_drain_tx_to_port(d, p, c, &peer_eof);
                }
                if (peer_eof || (pfds[i].revents & (POLLHUP | POLLERR | POLLNVAL))) {
                    /* Re-locate client in case TX error tore down port */
                    for (size_t k = 0U; k < p->num_clients; k++) {
                        if (p->clients[k]->cookie == meta[i].cookie) {
                            vtty_remove_client(d, p, k);
                            break;
                        }
                    }
                }
            }

            /* Phase 3: Existing ctl connections (reverse order safe on close) */
            for (size_t i = nfds; i > 0U; i--) {
                size_t idx = i - 1U;
                if (pfds[idx].revents == 0 || meta[idx].tag != PFD_CTL_CONN) continue;
                size_t ci = meta[idx].sub_idx;
                if (ci >= d->num_ctls || d->ctls[ci].fd != pfds[idx].fd) continue;

                if (pfds[idx].revents & (POLLERR | POLLNVAL)) {
                    vtty_close_ctl_conn(d, ci);
                    continue;
                }
                if (pfds[idx].revents & POLLIN) {
                    uint8_t msg[sizeof(struct vtty_ctl_req) + VTTY_MAX_PAYLOAD];
                    ssize_t n;
                    do {
                        n = recv(d->ctls[ci].fd, msg, sizeof(msg), MSG_DONTWAIT);
                    } while (n < 0 && errno == EINTR);
                    if (n == 0) {
                        vtty_close_ctl_conn(d, ci);
                        continue;
                    }
                    if (n < 0) {
                        if (errno != EAGAIN && errno != EWOULDBLOCK) {
                            vtty_close_ctl_conn(d, ci);
                        }
                        continue;
                    }
                    if ((size_t)n < sizeof(struct vtty_ctl_req)) {
                        vtty_send_ctl_resp(d->ctls[ci].fd, -EINVAL, NULL, 0U);
                        continue;
                    }
                    struct vtty_ctl_req req;
                    memcpy(&req, msg, sizeof(req));
                    if (req.magic != VTTY_MAGIC || req.version != VTTY_PROTO_VER ||
                        req.in_len > VTTY_MAX_PAYLOAD || req.out_cap > VTTY_MAX_PAYLOAD ||
                        (size_t)n != sizeof(struct vtty_ctl_req) + (size_t)req.in_len) {
                        vtty_send_ctl_resp(d->ctls[ci].fd, -EINVAL, NULL, 0U);
                        continue;
                    }
                    vtty_handle_ctl_request(d, &d->ctls[ci], &req,
                                            msg + sizeof(struct vtty_ctl_req));
                } else if (pfds[idx].revents & POLLHUP) {
                    vtty_close_ctl_conn(d, ci);
                }
            }

            /* Phase 4: Listeners & uevent socket */
            for (size_t i = 0U; i < nfds; i++) {
                if (pfds[i].revents == 0) continue;
                if (meta[i].tag == PFD_CTL_LISTEN && (pfds[i].revents & POLLIN)) {
                    vtty_accept_ctl(d);
                } else if (meta[i].tag == PFD_DATA_LISTEN && (pfds[i].revents & POLLIN)) {
                    vtty_accept_data(d);
                } else if (meta[i].tag == PFD_UEVENT) {
                    uint8_t ubuf[VUSB_MAX_UEVENT_LEN];
                    for (;;) {
                        ssize_t un = recv(d->uevent_fd, ubuf, sizeof(ubuf), MSG_DONTWAIT);
                        if (un > 0) {
                            need_rescan = true;
                        } else if (un == 0) {
                            close(d->uevent_fd);
                            d->uevent_fd = -1;
                            d->next_uevent_retry_ms = now + VTTY_UEVENT_RETRY_MS;
                            need_rescan = true;
                            break;
                        } else {
                            if (errno == EINTR) continue;
                            if (errno != EAGAIN && errno != EWOULDBLOCK) {
                                close(d->uevent_fd);
                                d->uevent_fd = -1;
                                d->next_uevent_retry_ms = now + VTTY_UEVENT_RETRY_MS;
                            }
                            break;
                        }
                    }
                }
            }
        }

        vtty_check_timers(d, now);

        if (d->uevent_fd < 0 && opts->usb_sock_path && opts->usb_sock_path[0] &&
            now >= d->next_uevent_retry_ms) {
            d->uevent_fd = vtty_subscribe_uevent(opts->usb_sock_path);
            d->next_uevent_retry_ms = now + VTTY_UEVENT_RETRY_MS;
            if (d->uevent_fd >= 0) need_rescan = true;
        }

        if (need_rescan || now >= d->next_rescan_ms) {
            vtty_rescan_sysfs(d, now);
            d->next_rescan_ms = now + ((d->uevent_fd >= 0) ? VTTY_UEVENT_RESCAN_MS : d->rescan_ms);
        }
    }

    free(pfds);
    free(meta);
    rc = 0;

shutdown:
    for (size_t i = 0U; i < d->num_ctls; i++) {
        close(d->ctls[i].fd);
    }
    d->num_ctls = 0U;

    for (size_t i = 0U; i < VTTY_TOTAL_SLOTS; i++) {
        if (d->ports[i].state == SLOT_ACTIVE) {
            vtty_port_teardown_usb(d, &d->ports[i], true);
            vtty_unpublish_port_files(d, &d->ports[i]);
        }
    }

    if (d->uevent_fd >= 0) close(d->uevent_fd);
    if (d->data_listen_fd >= 0) close(d->data_listen_fd);
    if (d->ctl_listen_fd >= 0) close(d->ctl_listen_fd);
    vtty_cleanup_directories(d);
    free(d);
    return rc;
}

#endif /* !ORONIX_USB_SERIAL_TEST || ORONIX_VTTY_DAEMON_TEST */

/* -------------------------------------------------------------------------
 * 9. CLI Argument Parsing & Main Entrypoint
 * ------------------------------------------------------------------------- */

#ifndef ORONIX_USB_SERIAL_TEST
static void print_usage(FILE *out) {
    fprintf(out,
        "Usage:\n"
        "  oronix-usb-serial [options] --rfc2217 [host:]port [--allow-non-loopback] [<dev>|--fd N]\n"
        "  oronix-usb-serial [options] --pty [symlink_path] [<dev>|--fd N]\n"
        "  oronix-usb-serial --vtty-daemon <vttyDir> [--usb-sock <path>] [--sys-usb <dir>]\n"
        "  oronix-usb-serial -h | --help | -V | --version\n"
        "\n"
        "Options:\n"
        "  --driver <name>       auto (default), cdc, ch340, cp210x, ftdi, pl2303\n"
        "  --interface <N>       Select USB interface number explicitly\n"
        "  --baud <rate>         Initial baud rate (default: 115200)\n"
        "  --dtr <0|1>           Initial DTR state (default: 0)\n"
        "  --rts <0|1>           Initial RTS state (default: 0)\n"
        "  --fd <N>              Use open usbfs file descriptor N (default: $ORONIX_USB_FD)\n"
        "  --rfc2217 [host:]port Start RFC 2217 TCP server (default host: 127.0.0.1)\n"
        "  --allow-non-loopback  Permit binding --rfc2217 to non-loopback address\n"
        "  --pty [symlink]       Expose raw Linux PTY (and optional symlink path)\n"
        "  --vtty-daemon <dir>   Run single-threaded virtual TTY daemon on <dir>\n"
        "  --usb-sock <path>     Control/uevent socket (default: $ORONIX_USB_SOCK or %s)\n"
        "  --sys-usb <dir>       USB sysfs directory (default: /sys/bus/usb/devices)\n"
        "\n"
        "Examples:\n"
        "  oronix-usb-serial --rfc2217 4000 /dev/bus/usb/001/002\n"
        "  esptool.py --port rfc2217://127.0.0.1:4000 chip_id\n"
        "  oronix-usb -e oronix-usb-serial --pty /tmp/ttyUSB0 /dev/bus/usb/001/002\n"
        "  oronix-usb-serial --vtty-daemon /run/oronix/vtty\n",
        VUSB_DEFAULT_GUEST_SOCK);
}

#ifdef ORONIX_USB_MULTICALL
int oronix_usb_serial_main(int argc, char **argv) {
#else
int main(int argc, char **argv) {
#endif
    enum serial_driver_type driver = DRV_AUTO;
    int forced_iface = -1;
    uint32_t baud = 115200U;
    bool dtr = false;
    bool rts = false;
    bool mode_rfc2217 = false;
    bool mode_pty = false;
    bool mode_vtty_daemon = false;
    bool allow_non_loopback = false;
    const char *rfc2217_spec = NULL;
    const char *pty_symlink = NULL;
    const char *vtty_dir = NULL;
    const char *env_usb_sock = getenv("ORONIX_USB_SOCK");
    const char *usb_sock_path = (env_usb_sock && env_usb_sock[0] != '\0')
        ? env_usb_sock : VUSB_DEFAULT_GUEST_SOCK;
    const char *sys_usb_dir = "/sys/bus/usb/devices";
    int explicit_fd = -1;
    const char *dev_path = NULL;
    const char *env_fd_str = getenv("ORONIX_USB_FD");

    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0) {
            print_usage(stdout);
            return 0;
        } else if (strcmp(arg, "-V") == 0 || strcmp(arg, "--version") == 0) {
            printf("oronix-usb-serial %s\n", ORONIX_USB_SERIAL_VERSION);
            return 0;
        } else if (strcmp(arg, "--driver") == 0) {
            if (i + 1 >= argc || !parse_driver_name(argv[i + 1], &driver)) {
                fprintf(stderr, "oronix-usb-serial: invalid --driver value\n");
                return 2;
            }
            i++;
        } else if (strncmp(arg, "--driver=", 9) == 0) {
            if (!parse_driver_name(arg + 9, &driver)) {
                fprintf(stderr, "oronix-usb-serial: invalid --driver value\n");
                return 2;
            }
        } else if (strcmp(arg, "--interface") == 0) {
            if (i + 1 >= argc || !parse_nonneg_int(argv[i + 1], &forced_iface) || forced_iface > 255) {
                fprintf(stderr, "oronix-usb-serial: invalid --interface value\n");
                return 2;
            }
            i++;
        } else if (strncmp(arg, "--interface=", 12) == 0) {
            if (!parse_nonneg_int(arg + 12, &forced_iface) || forced_iface > 255) {
                fprintf(stderr, "oronix-usb-serial: invalid --interface value\n");
                return 2;
            }
        } else if (strcmp(arg, "--baud") == 0) {
            if (i + 1 >= argc || !parse_u32_range(argv[i + 1], 50U, 12000000U, &baud)) {
                fprintf(stderr, "oronix-usb-serial: invalid --baud value\n");
                return 2;
            }
            i++;
        } else if (strncmp(arg, "--baud=", 7) == 0) {
            if (!parse_u32_range(arg + 7, 50U, 12000000U, &baud)) {
                fprintf(stderr, "oronix-usb-serial: invalid --baud value\n");
                return 2;
            }
        } else if (strcmp(arg, "--dtr") == 0) {
            uint32_t v = 0;
            if (i + 1 >= argc || !parse_u32_range(argv[i + 1], 0U, 1U, &v)) {
                fprintf(stderr, "oronix-usb-serial: --dtr requires 0 or 1\n");
                return 2;
            }
            dtr = (v != 0U);
            i++;
        } else if (strncmp(arg, "--dtr=", 6) == 0) {
            uint32_t v = 0;
            if (!parse_u32_range(arg + 6, 0U, 1U, &v)) {
                fprintf(stderr, "oronix-usb-serial: --dtr requires 0 or 1\n");
                return 2;
            }
            dtr = (v != 0U);
        } else if (strcmp(arg, "--rts") == 0) {
            uint32_t v = 0;
            if (i + 1 >= argc || !parse_u32_range(argv[i + 1], 0U, 1U, &v)) {
                fprintf(stderr, "oronix-usb-serial: --rts requires 0 or 1\n");
                return 2;
            }
            rts = (v != 0U);
            i++;
        } else if (strncmp(arg, "--rts=", 6) == 0) {
            uint32_t v = 0;
            if (!parse_u32_range(arg + 6, 0U, 1U, &v)) {
                fprintf(stderr, "oronix-usb-serial: --rts requires 0 or 1\n");
                return 2;
            }
            rts = (v != 0U);
        } else if (strcmp(arg, "--fd") == 0) {
            if (i + 1 >= argc || !parse_nonneg_int(argv[i + 1], &explicit_fd)) {
                fprintf(stderr, "oronix-usb-serial: --fd requires a non-negative integer\n");
                return 2;
            }
            i++;
        } else if (strncmp(arg, "--fd=", 5) == 0) {
            if (!parse_nonneg_int(arg + 5, &explicit_fd)) {
                fprintf(stderr, "oronix-usb-serial: --fd requires a non-negative integer\n");
                return 2;
            }
        } else if (strcmp(arg, "--allow-non-loopback") == 0) {
            allow_non_loopback = true;
        } else if (strcmp(arg, "--rfc2217") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "oronix-usb-serial: --rfc2217 requires [host:]port\n");
                return 2;
            }
            mode_rfc2217 = true;
            rfc2217_spec = argv[++i];
        } else if (strncmp(arg, "--rfc2217=", 10) == 0) {
            mode_rfc2217 = true;
            rfc2217_spec = arg + 10;
        } else if (strcmp(arg, "--pty") == 0) {
            mode_pty = true;
            if (i + 1 < argc) {
                const char *nxt = argv[i + 1];
                if (!pty_arg_looks_like_device(nxt, env_fd_str)) {
                    pty_symlink = nxt;
                    i++;
                }
            }
        } else if (strncmp(arg, "--pty=", 6) == 0) {
            mode_pty = true;
            if (arg[6] != '\0') pty_symlink = arg + 6;
        } else if (strcmp(arg, "--vtty-daemon") == 0) {
            if (i + 1 >= argc || !argv[i + 1][0]) {
                fprintf(stderr, "oronix-usb-serial: --vtty-daemon requires a directory path\n");
                return 2;
            }
            mode_vtty_daemon = true;
            vtty_dir = argv[++i];
        } else if (strncmp(arg, "--vtty-daemon=", 14) == 0) {
            if (arg[14] == '\0') {
                fprintf(stderr, "oronix-usb-serial: --vtty-daemon requires a directory path\n");
                return 2;
            }
            mode_vtty_daemon = true;
            vtty_dir = arg + 14;
        } else if (strcmp(arg, "--usb-sock") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "oronix-usb-serial: --usb-sock requires a path\n");
                return 2;
            }
            usb_sock_path = argv[++i];
        } else if (strncmp(arg, "--usb-sock=", 11) == 0) {
            usb_sock_path = arg + 11;
        } else if (strcmp(arg, "--sys-usb") == 0) {
            if (i + 1 >= argc || !argv[i + 1][0]) {
                fprintf(stderr, "oronix-usb-serial: --sys-usb requires a directory path\n");
                return 2;
            }
            sys_usb_dir = argv[++i];
        } else if (strncmp(arg, "--sys-usb=", 10) == 0) {
            if (arg[10] == '\0') {
                fprintf(stderr, "oronix-usb-serial: --sys-usb requires a directory path\n");
                return 2;
            }
            sys_usb_dir = arg + 10;
        } else if (arg[0] == '-') {
            fprintf(stderr, "oronix-usb-serial: unknown option: %s\n", arg);
            print_usage(stderr);
            return 2;
        } else if (!dev_path) {
            dev_path = arg;
        } else {
            fprintf(stderr, "oronix-usb-serial: unexpected argument: %s\n", arg);
            return 2;
        }
    }

    int mode_count = (mode_rfc2217 ? 1 : 0) + (mode_pty ? 1 : 0) + (mode_vtty_daemon ? 1 : 0);
    if (mode_count != 1) {
        fprintf(stderr, "oronix-usb-serial: specify exactly one of --rfc2217, --pty, or --vtty-daemon\n");
        print_usage(stderr);
        return 2;
    }

    if (mode_vtty_daemon) {
        if (dev_path != NULL || explicit_fd >= 0) {
            fprintf(stderr, "oronix-usb-serial: --vtty-daemon does not accept a device path or --fd\n");
            return 2;
        }
        g_stop_signal = 0;
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = handle_stop_signal;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGINT, &sa, NULL);
        sigaction(SIGTERM, &sa, NULL);
        signal(SIGPIPE, SIG_IGN);

        struct vtty_daemon_opts dopts;
        memset(&dopts, 0, sizeof(dopts));
        dopts.vtty_dir = vtty_dir;
        dopts.usb_sock_path = usb_sock_path;
        dopts.sys_usb_dir = sys_usb_dir;

        int drc = run_vtty_daemon(&dopts);
        if (drc < 0) {
            fprintf(stderr, "oronix-usb-serial: --vtty-daemon failed: %s\n", strerror(-drc));
            return 1;
        }
        return 0;
    }

    char bind_host[128] = {0};
    uint16_t bind_port = 0U;
    if (mode_rfc2217) {
        int brc = rfc2217_parse_bind_spec(rfc2217_spec, allow_non_loopback, false,
                                          bind_host, sizeof(bind_host), &bind_port);
        if (brc == -EACCES) {
            fprintf(stderr,
                "oronix-usb-serial: refusing to bind non-loopback address '%s' "
                "(pass --allow-non-loopback to override)\n",
                rfc2217_spec);
            return 2;
        }
        if (brc != 0) {
            fprintf(stderr, "oronix-usb-serial: invalid --rfc2217 address/port: %s\n", rfc2217_spec);
            return 2;
        }
    }

    /* Resolve USB FD from --fd, positional arg (path or inherited FD), or $ORONIX_USB_FD. */
    int usb_fd = -1;
    bool owns_usb_fd = false;
    if (explicit_fd >= 0) {
        usb_fd = explicit_fd;
    } else if (dev_path != NULL) {
        int parsed_fd = -1;
        if (is_all_digits(dev_path) &&
            ((env_fd_str && strcmp(dev_path, env_fd_str) == 0) || access(dev_path, F_OK) != 0) &&
            parse_nonneg_int(dev_path, &parsed_fd)) {
            usb_fd = parsed_fd;
        } else {
            usb_fd = open(dev_path, O_RDWR | O_CLOEXEC);
            if (usb_fd < 0) {
                fprintf(stderr, "oronix-usb-serial: cannot open %s: %s\n",
                        dev_path, strerror(errno));
                return 1;
            }
            owns_usb_fd = true;
        }
    } else if (env_fd_str && env_fd_str[0] != '\0') {
        if (!parse_nonneg_int(env_fd_str, &usb_fd)) {
            fprintf(stderr, "oronix-usb-serial: invalid ORONIX_USB_FD: %s\n", env_fd_str);
            return 2;
        }
    } else {
        fprintf(stderr, "oronix-usb-serial: missing USB device path, --fd, or ORONIX_USB_FD\n");
        print_usage(stderr);
        return 2;
    }

    uint8_t desc_buf[USB_MAX_DESC_BYTES];
    ssize_t desc_len = read_usbfs_descriptors(usb_fd, desc_buf, sizeof(desc_buf));
    if (desc_len < 18) {
        fprintf(stderr, "oronix-usb-serial: failed to read USB descriptors: %s\n",
                desc_len < 0 ? strerror((int)(-desc_len)) : "short descriptor");
        if (owns_usb_fd) close(usb_fd);
        return 1;
    }

    struct usb_parsed_desc parsed;
    if (usb_parse_descriptors(desc_buf, (size_t)desc_len, &parsed) != 0) {
        fprintf(stderr, "oronix-usb-serial: malformed USB descriptor stream\n");
        if (owns_usb_fd) close(usb_fd);
        return 1;
    }

    struct usb_serial_device_cfg dev_cfg;
    if (usb_serial_probe_device(&parsed, driver, forced_iface, &dev_cfg) != 0) {
        fprintf(stderr,
            "oronix-usb-serial: unsupported USB serial device %04x:%04x (try --driver)\n",
            parsed.vid, parsed.pid);
        if (owns_usb_fd) close(usb_fd);
        return 1;
    }

    struct usbfs_ctx uctx;
    uctx.fd = usb_fd;

    struct usb_serial_handle serial;
    memset(&serial, 0, sizeof(serial));
    serial.transport = make_usbfs_transport(&uctx);
    serial.dev = dev_cfg;
    serial.line.baud = baud;
    serial.line.data_bits = 8U;
    serial.line.parity = PARITY_NONE;
    serial.line.stop_bits = STOP_1;
    serial.line.dtr = dtr;
    serial.line.rts = rts;
    pthread_mutex_init(&serial.io_mu, NULL);

    int rc = serial_init_device(&serial);
    if (rc < 0) {
        fprintf(stderr, "oronix-usb-serial: failed to claim/initialize %04x:%04x (%s): %s\n",
                dev_cfg.vid, dev_cfg.pid, driver_name(dev_cfg.driver), strerror(-rc));
        pthread_mutex_destroy(&serial.io_mu);
        if (owns_usb_fd) close(usb_fd);
        return 1;
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_stop_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    int exit_code = 0;
    if (mode_rfc2217) {
        uint16_t actual_port = bind_port;
        int lfd = rfc2217_listen_socket(bind_host, bind_port, !allow_non_loopback, &actual_port);
        if (lfd < 0) {
            fprintf(stderr, "oronix-usb-serial: failed to bind %s:%u: %s\n",
                    bind_host, (unsigned)bind_port, strerror(-lfd));
            exit_code = 1;
        } else {
            fprintf(stderr,
                "oronix-usb-serial: %04x:%04x driver=%s if=%d/%d ep=0x%02x/0x%02x -> rfc2217://%s:%u\n",
                dev_cfg.vid, dev_cfg.pid, driver_name(dev_cfg.driver),
                dev_cfg.ctrl_iface, dev_cfg.data_iface,
                dev_cfg.bulk_in_ep, dev_cfg.bulk_out_ep,
                bind_host, (unsigned)actual_port);
            fflush(stderr);
            int srv_rc = run_rfc2217_server(&serial, lfd, NULL, false);
            close(lfd);
            if (srv_rc < 0 && !g_stop_signal) {
                fprintf(stderr, "oronix-usb-serial: USB device disconnected\n");
                exit_code = 1;
            }
        }
    } else {
        int mfd = -1;
        char slave_name[128] = {0};
        uint32_t initial_pty_baud = 0U;
        int prc = pty_open_raw(&mfd, slave_name, sizeof(slave_name), baud, &initial_pty_baud);
        if (prc < 0) {
            fprintf(stderr, "oronix-usb-serial: failed to allocate PTY: %s\n", strerror(-prc));
            exit_code = 1;
        } else {
            bool created_link = false;
            if (pty_symlink != NULL) {
                int lrc = pty_create_symlink(slave_name, pty_symlink);
                if (lrc < 0) {
                    fprintf(stderr, "oronix-usb-serial: failed to create symlink %s: %s\n",
                            pty_symlink, strerror(-lrc));
                    close(mfd);
                    exit_code = 1;
                    goto cleanup;
                }
                created_link = true;
            }
            printf("%s\n", slave_name);
            fflush(stdout);
            fprintf(stderr,
                "oronix-usb-serial: %04x:%04x driver=%s baud=%u -> %s%s%s%s\n",
                dev_cfg.vid, dev_cfg.pid, driver_name(dev_cfg.driver), baud,
                slave_name,
                created_link ? " (symlink " : "",
                created_link ? pty_symlink : "",
                created_link ? ")" : "");
            fflush(stderr);

            int brc = run_pty_bridge(&serial, mfd, initial_pty_baud, NULL);
            if (created_link) {
                pty_remove_owned_symlink(pty_symlink, slave_name);
            }
            close(mfd);
            if (brc < 0 && !g_stop_signal) {
                fprintf(stderr, "oronix-usb-serial: USB device disconnected\n");
                exit_code = 1;
            }
        }
    }

cleanup:
    serial_close_device(&serial);
    pthread_mutex_destroy(&serial.io_mu);
    if (owns_usb_fd) close(usb_fd);
    return exit_code;
}
#endif /* ORONIX_USB_SERIAL_TEST */
