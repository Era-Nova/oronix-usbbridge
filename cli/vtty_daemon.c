/*
 * vtty_daemon.c - Single-Threaded Async URB Virtual TTY Daemon (--vtty-daemon)
 * for Oronix UsbBridge (`oronix-usb-serial` / `oronix-usb-tools`).
 *
 * Implements the frozen `VTTY_MAGIC` ("TTY1") v1 AF_UNIX data (SOCK_STREAM) &
 * ctl (SOCK_SEQPACKET) wire protocol (`cli/jx_vtty_proto.h`) and subscribes to
 * live USB hotplug uevents over `VUSB_CTL_MAGIC` ("USB1") (`cli/jx_vusb_proto.h`).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/usbdevice_fs.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "jx_vusb_proto.h"
#include "jx_vtty_proto.h"
#include "usb_serial_internal.h"

#ifndef FIONREAD
#define FIONREAD 0x541B
#endif

/* Linux LP64 termios/termios2 bit constants (identical on aarch64 & x86_64). */
#define VTTY_CSIZE               0000060U
#define VTTY_CS5                 0000000U
#define VTTY_CS6                 0000020U
#define VTTY_CS7                 0000040U
#define VTTY_CS8                 0000060U
#define VTTY_CSTOPB              0000100U
#define VTTY_CREAD               0000200U
#define VTTY_PARENB              0000400U
#define VTTY_PARODD              0001000U
#define VTTY_HUPCL               0002000U
#define VTTY_CLOCAL              0004000U
#define VTTY_CMSPAR              010000000000U
#define VTTY_B115200             0010002U
#define VTTY_VTIME_IDX           5U
#define VTTY_VMIN_IDX            6U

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
#define VTTY_MAX_POLL_TIMEOUT_MS 60000ULL

struct vtty_probed_port {
    uint8_t kind; /* VTTY_KIND_ACM or VTTY_KIND_USB */
    struct usb_serial_device_cfg cfg;
};

static uint64_t vtty_now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0ULL;
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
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

static int vtty_create_empty_file(const char *path, mode_t mode) {
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode);
    if (fd < 0) return -errno;
    (void)fchmod(fd, mode);
    return (close(fd) == 0) ? 0 : -errno;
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

static void vtty_remove_path_recursive(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return;
    if (S_ISDIR(st.st_mode)) {
        vtty_remove_tree_children(path);
        (void)rmdir(path);
    } else {
        (void)unlink(path);
    }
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

/* Real Linux usbfs async URB backend */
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
    uint64_t grace_until_ms;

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
    char     dev_root[PATH_MAX];
    uint64_t grace_ms;
    uint64_t rescan_ms;

    int      lock_fd;
    bool     has_ctl_id;
    dev_t    ctl_dev;
    ino_t    ctl_ino;
    bool     has_data_id;
    dev_t    data_dev;
    ino_t    data_ino;

    bool     dev_view_active;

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

static size_t vtty_count_active_ports(const struct vtty_daemon *d) {
    size_t count = 0U;
    for (size_t i = 0U; i < VTTY_TOTAL_SLOTS; i++) {
        if (d->ports[i].state == SLOT_ACTIVE) count++;
    }
    return count;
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

/* Lock & socket inode ownership guards */
enum vtty_path_id_state {
    VTTY_ID_MATCH = 0,
    VTTY_ID_ABSENT,
    VTTY_ID_FOREIGN
};

static enum vtty_path_id_state vtty_check_path_id(
        const char *path,
        dev_t exp_dev,
        ino_t exp_ino) {
    struct stat st;
    if (lstat(path, &st) != 0) {
        return (errno == ENOENT) ? VTTY_ID_ABSENT : VTTY_ID_FOREIGN;
    }
    if (st.st_dev == exp_dev && st.st_ino == exp_ino) {
        return VTTY_ID_MATCH;
    }
    return VTTY_ID_FOREIGN;
}

static int vtty_acquire_lock(struct vtty_daemon *d) {
    char lock_path[PATH_MAX];
    int rc = vtty_join2(lock_path, sizeof(lock_path), d->vtty_dir, ".lock");
    if (rc < 0) return rc;

    int fd = open(lock_path, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0) return -errno;

    int frc;
    do {
        frc = flock(fd, LOCK_EX | LOCK_NB);
    } while (frc < 0 && errno == EINTR);
    if (frc < 0) {
        int err = errno;
        close(fd);
        if (err == EWOULDBLOCK || err == EAGAIN) {
            fprintf(stderr, "oronix-usb-serial: vtty-daemon already running on %s\n", d->vtty_dir);
            return -EBUSY;
        }
        return -err;
    }

    d->lock_fd = fd;
    return 0;
}

static void vtty_release_lock(struct vtty_daemon *d) {
    if (d->lock_fd >= 0) {
        close(d->lock_fd);
        d->lock_fd = -1;
    }
}

static bool vtty_owns_sockets(const struct vtty_daemon *d) {
    if (!d->has_ctl_id && !d->has_data_id) {
        /* Failed during startup before binding sockets while holding .lock */
        return d->lock_fd >= 0;
    }

    char ctl_path[PATH_MAX], data_path[PATH_MAX];
    enum vtty_path_id_state ctl_st = VTTY_ID_ABSENT;
    enum vtty_path_id_state data_st = VTTY_ID_ABSENT;

    if (d->has_ctl_id) {
        if (vtty_join2(ctl_path, sizeof(ctl_path), d->vtty_dir, "ctl") != 0) return false;
        ctl_st = vtty_check_path_id(ctl_path, d->ctl_dev, d->ctl_ino);
    }
    if (d->has_data_id) {
        if (vtty_join2(data_path, sizeof(data_path), d->vtty_dir, "data") != 0) return false;
        data_st = vtty_check_path_id(data_path, d->data_dev, d->data_ino);
    }

    if (ctl_st == VTTY_ID_FOREIGN || data_st == VTTY_ID_FOREIGN) {
        return false;
    }
    return (ctl_st == VTTY_ID_MATCH || data_st == VTTY_ID_MATCH);
}

/* Conditional <vttyDir>/dev-view lifecycle + real /dev snapshot */
static bool vtty_is_vtty_dev_name(const char *name) {
    return strncmp(name, "ttyACM", 6U) == 0 || strncmp(name, "ttyUSB", 6U) == 0;
}

static void vtty_destroy_dev_view(struct vtty_daemon *d) {
    char view_dir[PATH_MAX];
    if (vtty_join2(view_dir, sizeof(view_dir), d->vtty_dir, "dev-view") == 0) {
        char rm_dir[PATH_MAX];
        if (vtty_make_tmp_path(d->vtty_dir, rm_dir, sizeof(rm_dir)) == 0 &&
            rename(view_dir, rm_dir) == 0) {
            vtty_remove_path_recursive(rm_dir);
        } else {
            vtty_remove_path_recursive(view_dir);
        }
    }
    char tmp_dir[PATH_MAX];
    if (vtty_join2(tmp_dir, sizeof(tmp_dir), d->vtty_dir, "dev-view.tmp") == 0) {
        vtty_remove_path_recursive(tmp_dir);
    }
    d->dev_view_active = false;
}

static int vtty_create_dev_view(struct vtty_daemon *d) {
    char view_dir[PATH_MAX];
    char tmp_dir[PATH_MAX];
    if (vtty_join2(view_dir, sizeof(view_dir), d->vtty_dir, "dev-view") != 0 ||
        vtty_join2(tmp_dir, sizeof(tmp_dir), d->vtty_dir, "dev-view.tmp") != 0) {
        return -ENAMETOOLONG;
    }

    /* Guarantee <vttyDir>/dev-view does not exist while snapshotting d->dev_root,
     * so opendir("/dev") inside janux reads the real host /dev. */
    struct stat st;
    if (lstat(view_dir, &st) == 0) {
        vtty_destroy_dev_view(d);
    }
    vtty_remove_path_recursive(tmp_dir);

    if (mkdir(tmp_dir, 0755) != 0) {
        return -errno;
    }

    char src_path[PATH_MAX];
    char dst_path[PATH_MAX];

    /* 1. Best-effort snapshot of real /dev (ignore EACCES/ENOENT on strict SELinux). */
    DIR *dd = opendir(d->dev_root);
    if (dd) {
        struct dirent *ent;
        while ((ent = readdir(dd)) != NULL) {
            const char *name = ent->d_name;
            if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) continue;
            if (vtty_is_vtty_dev_name(name)) continue;
            if (vtty_join2(src_path, sizeof(src_path), d->dev_root, name) != 0) continue;
            if (vtty_join2(dst_path, sizeof(dst_path), tmp_dir, name) != 0) continue;

            unsigned char dtype = ent->d_type;
            if (dtype == DT_UNKNOWN) {
                if (lstat(src_path, &st) != 0) continue;
                if (S_ISDIR(st.st_mode)) dtype = DT_DIR;
                else if (S_ISLNK(st.st_mode)) dtype = DT_LNK;
                else dtype = DT_REG;
            }

            if (dtype == DT_DIR) {
                (void)vtty_mkdir_p(dst_path, 0755);
            } else if (dtype == DT_LNK) {
                char link_target[PATH_MAX];
                ssize_t rlen = readlink(src_path, link_target, sizeof(link_target) - 1U);
                if (rlen > 0) {
                    link_target[rlen] = '\0';
                    if (symlink(link_target, dst_path) != 0) {
                        (void)vtty_create_empty_file(dst_path, 0666);
                    }
                } else {
                    (void)vtty_create_empty_file(dst_path, 0666);
                }
            } else {
                (void)vtty_create_empty_file(dst_path, 0666);
            }
        }
        closedir(dd);
    }

    /* 2. Probe virtual-bound /dev entries even when opendir("/dev") fails (SELinux). */
    static const char *const probe_dirs[] = { "input", "bus", "dri" };
    for (size_t i = 0U; i < sizeof(probe_dirs) / sizeof(probe_dirs[0]); i++) {
        if (vtty_join2(src_path, sizeof(src_path), d->dev_root, probe_dirs[i]) == 0 &&
            access(src_path, F_OK) == 0 &&
            vtty_join2(dst_path, sizeof(dst_path), tmp_dir, probe_dirs[i]) == 0 &&
            lstat(dst_path, &st) != 0) {
            (void)vtty_mkdir_p(dst_path, 0755);
        }
    }
    for (unsigned int i = 0U; i < 16U; i++) {
        char hname[32];
        snprintf(hname, sizeof(hname), "hidraw%u", i);
        if (vtty_join2(src_path, sizeof(src_path), d->dev_root, hname) == 0 &&
            access(src_path, F_OK) == 0 &&
            vtty_join2(dst_path, sizeof(dst_path), tmp_dir, hname) == 0 &&
            lstat(dst_path, &st) != 0) {
            (void)vtty_create_empty_file(dst_path, 0660);
        }
    }

    /* 3. Ensure standard /dev baseline entries exist inside dev-view.tmp. */
    static const char *const base_files[] = {
        "null", "zero", "full", "random", "urandom", "tty", "ptmx"
    };
    for (size_t i = 0U; i < sizeof(base_files) / sizeof(base_files[0]); i++) {
        if (vtty_join2(dst_path, sizeof(dst_path), tmp_dir, base_files[i]) == 0 &&
            lstat(dst_path, &st) != 0) {
            (void)vtty_create_empty_file(dst_path, 0666);
        }
    }
    static const char *const base_dirs[] = { "pts", "shm", "bus" };
    for (size_t i = 0U; i < sizeof(base_dirs) / sizeof(base_dirs[0]); i++) {
        if (vtty_join2(dst_path, sizeof(dst_path), tmp_dir, base_dirs[i]) == 0 &&
            lstat(dst_path, &st) != 0) {
            (void)vtty_mkdir_p(dst_path, 0755);
        }
    }
    static const struct { const char *name; const char *target; } base_links[] = {
        { "fd",     "/proc/self/fd"   },
        { "stdin",  "/proc/self/fd/0" },
        { "stdout", "/proc/self/fd/1" },
        { "stderr", "/proc/self/fd/2" }
    };
    for (size_t i = 0U; i < sizeof(base_links) / sizeof(base_links[0]); i++) {
        if (vtty_join2(dst_path, sizeof(dst_path), tmp_dir, base_links[i].name) == 0 &&
            lstat(dst_path, &st) != 0) {
            if (symlink(base_links[i].target, dst_path) != 0) {
                /* Best-effort baseline symlink */
            }
        }
    }

    /* 4. Add all currently active virtual serial ports. */
    for (size_t i = 0U; i < VTTY_TOTAL_SLOTS; i++) {
        if (d->ports[i].state != SLOT_ACTIVE) continue;
        char pname[32];
        vtty_port_name(&d->ports[i], pname, sizeof(pname));
        if (vtty_join2(dst_path, sizeof(dst_path), tmp_dir, pname) == 0 &&
            lstat(dst_path, &st) != 0) {
            (void)vtty_create_empty_file(dst_path, 0660);
        }
    }

    /* 5. Publish dev-view atomically. */
    if (rename(tmp_dir, view_dir) != 0) {
        int err = errno;
        vtty_remove_path_recursive(tmp_dir);
        return -err;
    }
    d->dev_view_active = true;
    return 0;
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

    /* 4. <vttyDir>/dev/<pname> (and dev-view/<pname> if dev-view is already active) */
    if (vtty_join3(path, sizeof(path), d->vtty_dir, "dev", pname) == 0) {
        (void)vtty_write_file_atomic(d->vtty_dir, path, "", 0U, 0660);
    }
    if (d->dev_view_active &&
        vtty_join3(path, sizeof(path), d->vtty_dir, "dev-view", pname) == 0) {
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
    if (d->dev_view_active &&
        vtty_join3(path, sizeof(path), d->vtty_dir, "dev-view", pname) == 0) {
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
    int rc = vtty_mkdir_p(d->vtty_dir, 0755);
    if (rc != 0) return rc;

    static const char *const subdirs[] = {
        "dev", "sys-class-tty", "sys-dev-char", "udev-data"
    };
    char path[PATH_MAX];
    for (size_t i = 0U; i < sizeof(subdirs) / sizeof(subdirs[0]); i++) {
        if (vtty_join2(path, sizeof(path), d->vtty_dir, subdirs[i]) != 0) return -ENAMETOOLONG;
        rc = vtty_mkdir_p(path, 0755);
        if (rc != 0) return rc;
        vtty_remove_tree_children(path);
    }

    /* Do NOT create dev-view until >= 1 active virtual serial port exists;
     * clean any stale dev-view / dev-view.tmp left by a crashed instance. */
    vtty_destroy_dev_view(d);
    return 0;
}

static void vtty_cleanup_directories(struct vtty_daemon *d) {
    /* Only unlink sockets and wipe subdirectories if this daemon still owns them. */
    if (!vtty_owns_sockets(d)) {
        return;
    }

    char path[PATH_MAX];
    if (d->has_ctl_id &&
        vtty_join2(path, sizeof(path), d->vtty_dir, "ctl") == 0 &&
        vtty_check_path_id(path, d->ctl_dev, d->ctl_ino) == VTTY_ID_MATCH) {
        (void)unlink(path);
    }
    if (d->has_data_id &&
        vtty_join2(path, sizeof(path), d->vtty_dir, "data") == 0 &&
        vtty_check_path_id(path, d->data_dev, d->data_ino) == VTTY_ID_MATCH) {
        (void)unlink(path);
    }

    vtty_destroy_dev_view(d);

    static const char *const subdirs[] = {
        "dev", "sys-class-tty", "sys-dev-char", "udev-data"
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

static void vtty_expire_grace_slots(struct vtty_daemon *d, uint64_t now_ms) {
    for (size_t i = 0U; i < VTTY_TOTAL_SLOTS; i++) {
        if (d->ports[i].state == SLOT_RESERVED && now_ms >= d->ports[i].grace_until_ms) {
            d->ports[i].state = SLOT_FREE;
            d->ports[i].grace_until_ms = 0ULL;
        }
    }
}

static void vtty_rescan_sysfs(struct vtty_daemon *d, uint64_t now_ms) {
    /* 1. Expire stale grace reservations */
    vtty_expire_grace_slots(d, now_ms);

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
                memcpy(fp->serial_str, serial_str, sizeof(fp->serial_str));
                memcpy(fp->manufacturer, mfg_str, sizeof(fp->manufacturer));
                memcpy(fp->product, prod_str, sizeof(fp->product));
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
            /* Unpublish placeholders (and remove dev-view if count reaches 0) BEFORE
             * closing client sockets so clients waking on POLLHUP never observe stale nodes. */
            p->state = SLOT_RESERVED;
            p->unplugged_ms = now_ms;
            p->grace_until_ms = now_ms + d->grace_ms;
            vtty_unpublish_port_files(d, p);
            if (d->dev_view_active && vtty_count_active_ports(d) == 0U) {
                vtty_destroy_dev_view(d);
            }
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
        memcpy(chosen->sysfs_node, fp->sysfs_node, sizeof(chosen->sysfs_node));
        memcpy(chosen->serial_str, fp->serial_str, sizeof(chosen->serial_str));
        memcpy(chosen->manufacturer, fp->manufacturer, sizeof(chosen->manufacturer));
        memcpy(chosen->product, fp->product, sizeof(chosen->product));
        chosen->grace_until_ms = 0ULL;
        chosen->exclusive = false;
        chosen->excl_cookie = 0ULL;
        chosen->num_clients = 0U;
        chosen->usb_open = false;
        chosen->poll_fd = -1;
        vtty_init_default_termios(&chosen->tio);

        (void)vtty_publish_port_files(d, chosen);
        fp->matched = true;
    }

    /* 5. Reconcile conditional <vttyDir>/dev-view (0 <-> >0 transitions) */
    size_t active_now = vtty_count_active_ports(d);
    if (active_now > 0U && !d->dev_view_active) {
        (void)vtty_create_dev_view(d);
    } else if (active_now == 0U && d->dev_view_active) {
        vtty_destroy_dev_view(d);
    }
}

static void vtty_check_timers(struct vtty_daemon *d, uint64_t now_ms) {
    vtty_expire_grace_slots(d, now_ms);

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

static uint64_t vtty_rescan_interval_ms(const struct vtty_daemon *d) {
    if (d->uevent_fd >= 0) {
        return (d->rescan_ms > VTTY_UEVENT_RESCAN_MS) ? d->rescan_ms : VTTY_UEVENT_RESCAN_MS;
    }
    return d->rescan_ms;
}

static int vtty_compute_poll_timeout_ms(const struct vtty_daemon *d, uint64_t now_ms) {
    uint64_t next_wake = d->next_rescan_ms;
    if (d->uevent_fd < 0 && d->opts.usb_sock_path && d->opts.usb_sock_path[0] != '\0' &&
        d->next_uevent_retry_ms < next_wake) {
        next_wake = d->next_uevent_retry_ms;
    }
    for (size_t i = 0U; i < d->num_ctls; i++) {
        if (d->ctls[i].pend != PEND_NONE && d->ctls[i].deadline_ms < next_wake) {
            next_wake = d->ctls[i].deadline_ms;
        }
    }
    for (size_t i = 0U; i < VTTY_TOTAL_SLOTS; i++) {
        if (d->ports[i].state == SLOT_RESERVED && d->ports[i].grace_until_ms < next_wake) {
            next_wake = d->ports[i].grace_until_ms;
        }
    }

    if (next_wake <= now_ms) {
        return 0;
    }
    uint64_t diff = next_wake - now_ms;
    if (diff > VTTY_MAX_POLL_TIMEOUT_MS) {
        diff = VTTY_MAX_POLL_TIMEOUT_MS;
    }
    return (int)diff;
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

int run_vtty_daemon(const struct vtty_daemon_opts *opts) {
    if (!opts || !opts->vtty_dir || !opts->vtty_dir[0]) return -EINVAL;

    const char *sys_usb = (opts->sys_usb_dir && opts->sys_usb_dir[0])
        ? opts->sys_usb_dir : "/sys/bus/usb/devices";
    const char *sys_link_base = (opts->sys_usb_link_base && opts->sys_usb_link_base[0])
        ? opts->sys_usb_link_base : "/sys/devices/virtual/usb";
    const char *dev_root = (opts->dev_root && opts->dev_root[0])
        ? opts->dev_root : "/dev";

    if (strlen(opts->vtty_dir) >= PATH_MAX ||
        strlen(sys_usb) >= PATH_MAX ||
        strlen(sys_link_base) >= PATH_MAX ||
        strlen(dev_root) >= PATH_MAX) {
        return -ENAMETOOLONG;
    }

    struct vtty_daemon *d = (struct vtty_daemon *)calloc(1U, sizeof(*d));
    if (!d) return -ENOMEM;

    d->opts = *opts;
    memcpy(d->vtty_dir, opts->vtty_dir, strlen(opts->vtty_dir) + 1U);
    memcpy(d->sys_usb_dir, sys_usb, strlen(sys_usb) + 1U);
    memcpy(d->sys_usb_link_base, sys_link_base, strlen(sys_link_base) + 1U);
    memcpy(d->dev_root, dev_root, strlen(dev_root) + 1U);
    d->grace_ms = opts->grace_ms ? opts->grace_ms : VTTY_DEFAULT_GRACE_MS;
    d->rescan_ms = opts->rescan_ms ? opts->rescan_ms : VTTY_DEFAULT_RESCAN_MS;
    d->lock_fd = -1;
    d->ctl_listen_fd = -1;
    d->data_listen_fd = -1;
    d->uevent_fd = -1;

    struct vtty_usbfs_backend_ctx usbfs_bctx;
    usbfs_bctx.usb_sock_path = opts->usb_sock_path;
    if (opts->backend) {
        d->backend = *opts->backend;
    } else {
        d->backend.ctx = &usbfs_bctx;
        d->backend.open_dev = vtty_usbfs_open_dev;
        d->backend.close_dev = vtty_usbfs_close_dev;
        d->backend.fill_transport = vtty_usbfs_fill_transport;
        d->backend.submit_rx = vtty_usbfs_submit_rx;
        d->backend.submit_tx = vtty_usbfs_submit_tx;
        d->backend.discard_all = vtty_usbfs_discard_all_cb;
        d->backend.reap_urb = vtty_usbfs_reap_urb;
        d->backend.get_modem_status = NULL;
    }

    for (size_t i = 0U; i < VTTY_MAX_PORTS; i++) {
        d->ports[i].kind = VTTY_KIND_ACM;
        d->ports[i].idx = (uint8_t)i;
        d->ports[i].poll_fd = -1;
        d->ports[VTTY_MAX_PORTS + i].kind = VTTY_KIND_USB;
        d->ports[VTTY_MAX_PORTS + i].idx = (uint8_t)i;
        d->ports[VTTY_MAX_PORTS + i].poll_fd = -1;
    }

    /* Acquire exclusive <vttyDir>/.lock BEFORE touching anything in <vttyDir>. */
    int rc = vtty_mkdir_p(d->vtty_dir, 0755);
    if (rc < 0) {
        free(d);
        return rc;
    }
    rc = vtty_acquire_lock(d);
    if (rc < 0) {
        free(d);
        return rc;
    }

    rc = vtty_init_directories(d);
    if (rc < 0) {
        vtty_release_lock(d);
        free(d);
        return rc;
    }

    char ctl_path[PATH_MAX], data_path[PATH_MAX];
    if (vtty_join2(ctl_path, sizeof(ctl_path), d->vtty_dir, "ctl") != 0 ||
        vtty_join2(data_path, sizeof(data_path), d->vtty_dir, "data") != 0) {
        rc = -ENAMETOOLONG;
        goto shutdown;
    }

    d->ctl_listen_fd = vtty_bind_unix_socket(ctl_path, SOCK_SEQPACKET);
    if (d->ctl_listen_fd < 0) {
        rc = d->ctl_listen_fd;
        goto shutdown;
    }
    {
        struct stat st;
        if (lstat(ctl_path, &st) == 0) {
            d->has_ctl_id = true;
            d->ctl_dev = st.st_dev;
            d->ctl_ino = st.st_ino;
        }
    }

    d->data_listen_fd = vtty_bind_unix_socket(data_path, SOCK_STREAM);
    if (d->data_listen_fd < 0) {
        rc = d->data_listen_fd;
        goto shutdown;
    }
    {
        struct stat st;
        if (lstat(data_path, &st) == 0) {
            d->has_data_id = true;
            d->data_dev = st.st_dev;
            d->data_ino = st.st_ino;
        }
    }

    uint64_t now = vtty_now_ms();
    d->uevent_fd = vtty_subscribe_uevent(opts->usb_sock_path);
    d->next_uevent_retry_ms = now + VTTY_UEVENT_RETRY_MS;
    vtty_rescan_sysfs(d, now);
    d->next_rescan_ms = now + vtty_rescan_interval_ms(d);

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
        int timeout_ms = vtty_compute_poll_timeout_ms(d, now);

        int prc = poll(pfds, (nfds_t)nfds, timeout_ms);
        if (opts->poll_wakeups_out) {
            (*opts->poll_wakeups_out)++;
        }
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
            d->next_rescan_ms = now + vtty_rescan_interval_ms(d);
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

    bool owns_dir = vtty_owns_sockets(d);
    for (size_t i = 0U; i < VTTY_TOTAL_SLOTS; i++) {
        if (d->ports[i].state == SLOT_ACTIVE) {
            vtty_port_teardown_usb(d, &d->ports[i], true);
            if (owns_dir) {
                vtty_unpublish_port_files(d, &d->ports[i]);
            }
        }
    }

    if (d->uevent_fd >= 0) close(d->uevent_fd);
    if (d->data_listen_fd >= 0) close(d->data_listen_fd);
    if (d->ctl_listen_fd >= 0) close(d->ctl_listen_fd);
    vtty_cleanup_directories(d);
    vtty_release_lock(d);
    free(d);
    return rc;
}
