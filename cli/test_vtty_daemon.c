/*
 * Comprehensive host unit & E2E test suite for oronix-usb-tools multi-call
 * dispatch and `oronix-usb-serial --vtty-daemon` (jx_vtty_proto.h v1).
 *
 * Covers:
 *   1. Multi-call binary dispatch (explicit applet arg, aliases, basename symlinks,
 *      and live SIGTERM clean shutdown + directory cleanup)
 *   2. Descriptor classification for all 5 serial chipsets + CH343 (1a86:55d3)
 *      CDC-ACM vs vendor fallback + ESP32-S3 composite CDC+JTAG isolation +
 *      abstract peer address parser validation
 *   3. Atomic <vttyDir> creation, pyserial SysFS realpath traversal, default
 *      Contract B symlink target, zero usbfs open during scan, lazy claim &
 *      per-interface claim (JTAG untouched), release on last client close
 *   4. Full AF_UNIX data (SOCK_STREAM + 8B open_ack) & ctl (SOCK_SEQPACKET) E2E:
 *      RX/TX streaming, FTDI 2B status stripping, TCGETS/TCSETS/TCGETS2/TCSETS2
 *      (921600 & 74880 BOTHER), TIOCMGET/TIOCMSET/TIOCMBIS/TIOCMBIC atomic
 *      DTR/RTS, TIOCOUTQ, async TCSBRK(1) & TCSETSW2 TX drain, TCFLSH,
 *      TIOCSBRK/TIOCCBRK, TIOCEXCL/TIOCNXCL, VTTY_CMD_FLOCK (conflict,
 *      re-entry, blocking wake on unlock & close)
 *   5. Live usb.sock VUSB_OP_SUBSCRIBE_UEVENT hotplug: immediate POLLHUP +
 *      placeholder unlink on unplug, 10s grace reservation blocking unrelated
 *      device from stealing ttyACM0, and exact ttyACM0 slot reuse on replug
 *   6. Conditional dev-view lifecycle (absent at 0 ports, real /dev snapshot +
 *      SELinux-safe probes at >=1 ports, removed when count drops to 0)
 *   7. Real-deadline idle poll() sleep (no 20 Hz timer wakeup when idle)
 *   8. Concurrent daemon .lock rejection & inode-guarded shutdown cleanup
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "vtty_daemon.c"
#include <sys/wait.h>

static int g_passed = 0;

static void check(bool cond, const char *msg) {
    if (!cond) {
        fprintf(stderr, "FAIL: %s\n", msg);
        exit(1);
    }
    g_passed++;
}

/* -------------------------------------------------------------------------
 * Synthetic USB Descriptor Builder & Sysfs Fixture Helpers
 * ------------------------------------------------------------------------- */

struct desc_builder {
    uint8_t buf[1024];
    size_t  len;
};

static void db_init_device(struct desc_builder *b, uint16_t vid, uint16_t pid, uint8_t cls) {
    memset(b, 0, sizeof(*b));
    uint8_t dev[18] = {
        18, USB_DESC_DEVICE, 0x00, 0x02,
        cls, 0x00, 0x00, 64,
        (uint8_t)(vid & 0xFFU), (uint8_t)(vid >> 8),
        (uint8_t)(pid & 0xFFU), (uint8_t)(pid >> 8),
        0x00, 0x01, 1, 2, 3, 1
    };
    memcpy(b->buf, dev, sizeof(dev));
    b->len = sizeof(dev);
    uint8_t cfg[9] = { 9, USB_DESC_CONFIG, 9, 0, 1, 1, 0, 0x80, 50 };
    memcpy(b->buf + b->len, cfg, sizeof(cfg));
    b->len += sizeof(cfg);
}

static void db_add_iface(struct desc_builder *b, uint8_t num, uint8_t alt,
                         uint8_t cls, uint8_t sub, uint8_t proto) {
    uint8_t iface[9] = { 9, USB_DESC_INTERFACE, num, alt, 2, cls, sub, proto, 0 };
    memcpy(b->buf + b->len, iface, sizeof(iface));
    b->len += sizeof(iface);
}

static void db_add_cdc_union(struct desc_builder *b, uint8_t ctrl_if, uint8_t data_if) {
    uint8_t u[5] = { 5, USB_DESC_CS_INTERFACE, 0x06, ctrl_if, data_if };
    memcpy(b->buf + b->len, u, sizeof(u));
    b->len += sizeof(u);
}

static void db_add_ep(struct desc_builder *b, uint8_t addr, uint8_t attrs, uint16_t mps) {
    uint8_t ep[7] = {
        7, USB_DESC_ENDPOINT, addr, attrs,
        (uint8_t)(mps & 0xFFU), (uint8_t)(mps >> 8), 0
    };
    memcpy(b->buf + b->len, ep, sizeof(ep));
    b->len += sizeof(ep);
}

static void build_esp32s3_desc(struct desc_builder *b) {
    db_init_device(b, 0x303AU, 0x1001U, 0xEFU);
    db_add_iface(b, 0, 0, USB_CLASS_COMM, USB_SUBCLASS_ACM, 0x01);
    db_add_cdc_union(b, 0, 1);
    db_add_ep(b, 0x82, 0x03, 64);
    db_add_iface(b, 1, 0, USB_CLASS_CDC_DATA, 0x00, 0x00);
    db_add_ep(b, 0x81, 0x02, 64);
    db_add_ep(b, 0x01, 0x02, 64);
    /* Interface 2: JTAG vendor interface (must NEVER be claimed!) */
    db_add_iface(b, 2, 0, 0xFF, 0xFF, 0x01);
    db_add_ep(b, 0x83, 0x02, 64);
    db_add_ep(b, 0x03, 0x02, 64);
}

static void build_arduino_cdc_desc(struct desc_builder *b) {
    db_init_device(b, 0x2341U, 0x0043U, 0x02U);
    db_add_iface(b, 0, 0, USB_CLASS_COMM, USB_SUBCLASS_ACM, 0x01);
    db_add_cdc_union(b, 0, 1);
    db_add_ep(b, 0x82, 0x03, 8);
    db_add_iface(b, 1, 0, USB_CLASS_CDC_DATA, 0x00, 0x00);
    db_add_ep(b, 0x83, 0x02, 64);
    db_add_ep(b, 0x04, 0x02, 64);
}

static void build_ft232r_desc(struct desc_builder *b) {
    db_init_device(b, 0x0403U, 0x6001U, 0x00U);
    db_add_iface(b, 0, 0, 0xFF, 0xFF, 0xFF);
    db_add_ep(b, 0x81, 0x02, 64);
    db_add_ep(b, 0x02, 0x02, 64);
}

static void build_ch343_cdc_desc(struct desc_builder *b) {
    db_init_device(b, 0x1A86U, 0x55D3U, 0x02U);
    db_add_iface(b, 0, 0, USB_CLASS_COMM, USB_SUBCLASS_ACM, 0x01);
    db_add_cdc_union(b, 0, 1);
    db_add_ep(b, 0x81, 0x03, 8);
    db_add_iface(b, 1, 0, USB_CLASS_CDC_DATA, 0x00, 0x00);
    db_add_ep(b, 0x82, 0x02, 64);
    db_add_ep(b, 0x02, 0x02, 64);
}

static void build_ch343_vendor_desc(struct desc_builder *b) {
    db_init_device(b, 0x1A86U, 0x55D3U, 0xFFU);
    db_add_iface(b, 0, 0, 0xFF, 0x01, 0x02);
    db_add_ep(b, 0x82, 0x02, 32);
    db_add_ep(b, 0x02, 0x02, 32);
}

static void build_ch340_desc(struct desc_builder *b) {
    db_init_device(b, 0x1A86U, 0x7523U, 0xFFU);
    db_add_iface(b, 0, 0, 0xFF, 0x01, 0x02);
    db_add_ep(b, 0x82, 0x02, 32);
    db_add_ep(b, 0x02, 0x02, 32);
}

static void build_cp2102_desc(struct desc_builder *b) {
    db_init_device(b, 0x10C4U, 0xEA60U, 0x00U);
    db_add_iface(b, 0, 0, 0xFF, 0x00, 0x00);
    db_add_ep(b, 0x81, 0x02, 64);
    db_add_ep(b, 0x01, 0x02, 64);
}

static void build_pl2303_desc(struct desc_builder *b, uint16_t pid) {
    db_init_device(b, 0x067BU, pid, 0x00U);
    db_add_iface(b, 0, 0, 0xFF, 0x00, 0x00);
    db_add_ep(b, 0x83, 0x02, 64);
    db_add_ep(b, 0x02, 0x02, 64);
}

static void write_file_str(const char *path, const char *s) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    check(fd >= 0, "open file for writing fixture");
    size_t len = strlen(s);
    check(write(fd, s, len) == (ssize_t)len, "write fixture text");
    close(fd);
}

static void write_file_bin(const char *path, const uint8_t *buf, size_t len) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    check(fd >= 0, "open file for binary fixture");
    check(write(fd, buf, len) == (ssize_t)len, "write fixture binary");
    close(fd);
}

static bool read_file_str(const char *path, char *out, size_t cap) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    ssize_t n = read(fd, out, cap - 1U);
    close(fd);
    if (n < 0) return false;
    out[n] = '\0';
    return true;
}

static void add_sysfs_usb_device(
        const char *sys_root,
        uint16_t bus,
        uint16_t dev,
        const struct desc_builder *desc,
        const char *vid_hex,
        const char *pid_hex,
        const char *serial,
        const char *mfg,
        const char *prod,
        int ifnum) {
    char node[32];
    snprintf(node, sizeof(node), "%u-%u", (unsigned)bus, (unsigned)dev);

    char virt_usb[PATH_MAX], dev_dir[PATH_MAX], if_dir[PATH_MAX], bus_devs[PATH_MAX], bus_subsys[PATH_MAX];
    check(vtty_join2(virt_usb, sizeof(virt_usb), sys_root, "devices/virtual/usb") == 0, "join virt_usb");
    check(vtty_join2(dev_dir, sizeof(dev_dir), virt_usb, node) == 0, "join dev_dir");
    check(vtty_join2(bus_devs, sizeof(bus_devs), sys_root, "bus/usb/devices") == 0, "join bus_devs");
    check(vtty_join2(bus_subsys, sizeof(bus_subsys), sys_root, "bus/usb") == 0, "join bus_subsys");

    char p[PATH_MAX];
    check(vtty_mkdir_p(dev_dir, 0755) == 0, "mkdir dev_dir");

    char num_s[32];
    snprintf(num_s, sizeof(num_s), "%u\n", (unsigned)bus);
    check(vtty_join2(p, sizeof(p), dev_dir, "busnum") == 0, "j"); write_file_str(p, num_s);
    snprintf(num_s, sizeof(num_s), "%u\n", (unsigned)dev);
    check(vtty_join2(p, sizeof(p), dev_dir, "devnum") == 0, "j"); write_file_str(p, num_s);
    check(vtty_join2(p, sizeof(p), dev_dir, "idVendor") == 0, "j"); write_file_str(p, vid_hex);
    check(vtty_join2(p, sizeof(p), dev_dir, "idProduct") == 0, "j"); write_file_str(p, pid_hex);
    check(vtty_join2(p, sizeof(p), dev_dir, "bConfigurationValue") == 0, "j"); write_file_str(p, "1\n");
    if (serial) { check(vtty_join2(p, sizeof(p), dev_dir, "serial") == 0, "j"); write_file_str(p, serial); }
    if (mfg)    { check(vtty_join2(p, sizeof(p), dev_dir, "manufacturer") == 0, "j"); write_file_str(p, mfg); }
    if (prod)   { check(vtty_join2(p, sizeof(p), dev_dir, "product") == 0, "j"); write_file_str(p, prod); }
    check(vtty_join2(p, sizeof(p), dev_dir, "descriptors") == 0, "j");
    write_file_bin(p, desc->buf, desc->len);

    char if_name[64];
    snprintf(if_name, sizeof(if_name), "%s:1.%d", node, ifnum);
    check(vtty_join2(if_dir, sizeof(if_dir), dev_dir, if_name) == 0, "join if_dir");
    check(vtty_mkdir_p(if_dir, 0755) == 0, "mkdir if_dir");
    check(vtty_join2(p, sizeof(p), if_dir, "subsystem") == 0, "join if subsystem");
    (void)unlink(p);
    check(symlink(bus_subsys, p) == 0, "symlink if subsystem -> bus/usb");

    /* Link in bus/usb/devices/<node> -> dev_dir */
    check(vtty_join2(p, sizeof(p), bus_devs, node) == 0, "join bus_devs link");
    (void)unlink(p);
    check(symlink(dev_dir, p) == 0, "symlink bus/usb/devices/<node>");
}

static void remove_sysfs_usb_device(const char *sys_root, uint16_t bus, uint16_t dev) {
    char node[32];
    snprintf(node, sizeof(node), "%u-%u", (unsigned)bus, (unsigned)dev);
    char p[PATH_MAX];
    if (vtty_join3(p, sizeof(p), sys_root, "bus/usb/devices", node) == 0) {
        (void)unlink(p);
    }
    if (vtty_join3(p, sizeof(p), sys_root, "devices/virtual/usb", node) == 0) {
        vtty_remove_tree_children(p);
        (void)rmdir(p);
    }
}

/* -------------------------------------------------------------------------
 * Injectable Async Mock USB Backend (pipe-driven URB completions)
 * ------------------------------------------------------------------------- */

struct mock_ctrl_rec {
    uint8_t  rt;
    uint8_t  req;
    uint16_t val;
    uint16_t idx;
    uint16_t len;
    uint8_t  data[16];
};

struct mock_urb_entry {
    bool   active;
    bool   completed;
    bool   is_tx;
    void  *tag;
    uint8_t *rx_buf;
    size_t rx_cap;
    size_t actual_len;
    int    status;
};

struct mock_vtty_dev {
    pthread_mutex_t mu;
    uint16_t bus;
    uint16_t dev;
    struct usb_serial_device_cfg cfg;
    int notify_pipe[2]; /* read end = poll_fd (POLLIN); write end wakes daemon */

    int open_count;
    int close_count;
    int claimed_ifaces[16];
    size_t num_claimed;
    int released_ifaces[16];
    size_t num_released;

    struct mock_ctrl_rec ctrls[64];
    size_t num_ctrls;

    uint8_t tx_log[16384];
    size_t  tx_log_len;

    uint8_t rx_pending[4096];
    size_t  rx_pending_len;

    bool hold_tx;
    uint32_t modem_status_bits;
    struct mock_urb_entry urbs[8];
};

struct mock_vtty_backend_ctx {
    pthread_mutex_t mu;
    struct mock_vtty_dev devs[8];
    size_t num_devs;
    int total_opens;
    int total_closes;
};

static struct mock_vtty_dev *mock_backend_register(
        struct mock_vtty_backend_ctx *b,
        uint16_t bus,
        uint16_t dev) {
    pthread_mutex_lock(&b->mu);
    check(b->num_devs < 8U, "mock dev cap");
    struct mock_vtty_dev *d = &b->devs[b->num_devs++];
    memset(d, 0, sizeof(*d));
    pthread_mutex_init(&d->mu, NULL);
    d->bus = bus;
    d->dev = dev;
    d->notify_pipe[0] = -1;
    d->notify_pipe[1] = -1;
    pthread_mutex_unlock(&b->mu);
    return d;
}

static void mock_dev_wake_locked(struct mock_vtty_dev *d) {
    if (d->notify_pipe[1] >= 0) {
        uint8_t b = 1;
        ssize_t r = write(d->notify_pipe[1], &b, 1);
        (void)r;
    }
}

static void mock_dev_try_complete_rx_locked(struct mock_vtty_dev *d) {
    if (d->rx_pending_len == 0U) return;
    for (size_t i = 0U; i < 8U; i++) {
        struct mock_urb_entry *u = &d->urbs[i];
        if (u->active && !u->completed && !u->is_tx) {
            size_t n = d->rx_pending_len;
            if (n > u->rx_cap) n = u->rx_cap;
            memcpy(u->rx_buf, d->rx_pending, n);
            memmove(d->rx_pending, d->rx_pending + n, d->rx_pending_len - n);
            d->rx_pending_len -= n;
            u->actual_len = n;
            u->status = 0;
            u->completed = true;
            mock_dev_wake_locked(d);
            break;
        }
    }
}

static void mock_dev_inject_rx(struct mock_vtty_dev *d, const uint8_t *data, size_t len) {
    pthread_mutex_lock(&d->mu);
    check(d->rx_pending_len + len <= sizeof(d->rx_pending), "mock rx overflow");
    memcpy(d->rx_pending + d->rx_pending_len, data, len);
    d->rx_pending_len += len;
    mock_dev_try_complete_rx_locked(d);
    pthread_mutex_unlock(&d->mu);
}

static void mock_dev_release_held_tx(struct mock_vtty_dev *d) {
    pthread_mutex_lock(&d->mu);
    d->hold_tx = false;
    for (size_t i = 0U; i < 8U; i++) {
        struct mock_urb_entry *u = &d->urbs[i];
        if (u->active && !u->completed && u->is_tx) {
            u->status = 0;
            u->completed = true;
            mock_dev_wake_locked(d);
        }
    }
    pthread_mutex_unlock(&d->mu);
}

static int mock_tr_ctrl(void *vctx, uint8_t rt, uint8_t req, uint16_t val, uint16_t idx,
                        void *data, uint16_t len, unsigned int timeout_ms) {
    (void)timeout_ms;
    struct mock_vtty_dev *d = (struct mock_vtty_dev *)vctx;
    pthread_mutex_lock(&d->mu);
    if (d->num_ctrls < 64U) {
        struct mock_ctrl_rec *r = &d->ctrls[d->num_ctrls++];
        r->rt = rt;
        r->req = req;
        r->val = val;
        r->idx = idx;
        r->len = len;
        if (data && len > 0U && len <= sizeof(r->data)) memcpy(r->data, data, len);
    }
    pthread_mutex_unlock(&d->mu);
    return (int)len;
}

static int mock_tr_bulk(void *vctx, uint8_t ep, void *data, int len, unsigned int timeout_ms) {
    (void)vctx; (void)ep; (void)data; (void)len; (void)timeout_ms;
    return -ENOSYS;
}

static int mock_tr_clear_halt(void *vctx, uint8_t ep) {
    (void)vctx; (void)ep;
    return 0;
}

static int mock_tr_claim(void *vctx, int iface) {
    struct mock_vtty_dev *d = (struct mock_vtty_dev *)vctx;
    pthread_mutex_lock(&d->mu);
    if (d->num_claimed < 16U) d->claimed_ifaces[d->num_claimed++] = iface;
    pthread_mutex_unlock(&d->mu);
    return 0;
}

static int mock_tr_release(void *vctx, int iface) {
    struct mock_vtty_dev *d = (struct mock_vtty_dev *)vctx;
    pthread_mutex_lock(&d->mu);
    if (d->num_released < 16U) d->released_ifaces[d->num_released++] = iface;
    pthread_mutex_unlock(&d->mu);
    return 0;
}

static int mock_be_open(void *vctx, uint16_t bus, uint16_t dev,
                        const struct usb_serial_device_cfg *cfg,
                        void **out_dev_ctx, int *out_poll_fd, short *out_poll_events) {
    struct mock_vtty_backend_ctx *b = (struct mock_vtty_backend_ctx *)vctx;
    pthread_mutex_lock(&b->mu);
    struct mock_vtty_dev *found = NULL;
    for (size_t i = 0U; i < b->num_devs; i++) {
        if (b->devs[i].bus == bus && b->devs[i].dev == dev) {
            found = &b->devs[i];
            break;
        }
    }
    if (!found) {
        pthread_mutex_unlock(&b->mu);
        return -ENODEV;
    }
    b->total_opens++;
    pthread_mutex_unlock(&b->mu);

    pthread_mutex_lock(&found->mu);
    if (pipe(found->notify_pipe) != 0) {
        pthread_mutex_unlock(&found->mu);
        return -errno;
    }
    for (int k = 0; k < 2; k++) {
        int fl = fcntl(found->notify_pipe[k], F_GETFL);
        if (fl >= 0) (void)fcntl(found->notify_pipe[k], F_SETFL, fl | O_NONBLOCK);
    }
    found->cfg = *cfg;
    found->open_count++;
    memset(found->urbs, 0, sizeof(found->urbs));
    *out_dev_ctx = found;
    *out_poll_fd = found->notify_pipe[0];
    *out_poll_events = POLLIN;
    pthread_mutex_unlock(&found->mu);
    return 0;
}

static void mock_be_close(void *vctx, void *dev_ctx) {
    struct mock_vtty_backend_ctx *b = (struct mock_vtty_backend_ctx *)vctx;
    struct mock_vtty_dev *d = (struct mock_vtty_dev *)dev_ctx;
    pthread_mutex_lock(&b->mu);
    b->total_closes++;
    pthread_mutex_unlock(&b->mu);

    pthread_mutex_lock(&d->mu);
    d->close_count++;
    if (d->notify_pipe[0] >= 0) { close(d->notify_pipe[0]); d->notify_pipe[0] = -1; }
    if (d->notify_pipe[1] >= 0) { close(d->notify_pipe[1]); d->notify_pipe[1] = -1; }
    memset(d->urbs, 0, sizeof(d->urbs));
    pthread_mutex_unlock(&d->mu);
}

static void mock_be_fill_transport(void *vctx, void *dev_ctx, struct usb_transport *t) {
    (void)vctx;
    t->ctx = dev_ctx;
    t->control_transfer = mock_tr_ctrl;
    t->bulk_transfer = mock_tr_bulk;
    t->clear_halt = mock_tr_clear_halt;
    t->disconnect_and_claim = mock_tr_claim;
    t->release_interface = mock_tr_release;
}

static int mock_be_submit_rx(void *vctx, void *dev_ctx, uint8_t ep,
                             uint8_t *buf, size_t len, void *tag) {
    (void)vctx; (void)ep;
    struct mock_vtty_dev *d = (struct mock_vtty_dev *)dev_ctx;
    pthread_mutex_lock(&d->mu);
    int rc = -EBUSY;
    for (size_t i = 0U; i < 8U; i++) {
        if (!d->urbs[i].active) {
            d->urbs[i].active = true;
            d->urbs[i].completed = false;
            d->urbs[i].is_tx = false;
            d->urbs[i].tag = tag;
            d->urbs[i].rx_buf = buf;
            d->urbs[i].rx_cap = len;
            d->urbs[i].actual_len = 0U;
            d->urbs[i].status = 0;
            rc = 0;
            break;
        }
    }
    mock_dev_try_complete_rx_locked(d);
    pthread_mutex_unlock(&d->mu);
    return rc;
}

static int mock_be_submit_tx(void *vctx, void *dev_ctx, uint8_t ep,
                             const uint8_t *buf, size_t len, void *tag) {
    (void)vctx; (void)ep;
    struct mock_vtty_dev *d = (struct mock_vtty_dev *)dev_ctx;
    pthread_mutex_lock(&d->mu);
    int rc = -EBUSY;
    for (size_t i = 0U; i < 8U; i++) {
        if (!d->urbs[i].active) {
            d->urbs[i].active = true;
            d->urbs[i].is_tx = true;
            d->urbs[i].tag = tag;
            d->urbs[i].actual_len = len;
            d->urbs[i].status = 0;
            if (d->tx_log_len + len <= sizeof(d->tx_log)) {
                memcpy(d->tx_log + d->tx_log_len, buf, len);
                d->tx_log_len += len;
            }
            if (d->hold_tx) {
                d->urbs[i].completed = false;
            } else {
                d->urbs[i].completed = true;
                mock_dev_wake_locked(d);
            }
            rc = 0;
            break;
        }
    }
    pthread_mutex_unlock(&d->mu);
    return rc;
}

static int mock_be_discard_all(void *vctx, void *dev_ctx) {
    (void)vctx;
    struct mock_vtty_dev *d = (struct mock_vtty_dev *)dev_ctx;
    pthread_mutex_lock(&d->mu);
    memset(d->urbs, 0, sizeof(d->urbs));
    pthread_mutex_unlock(&d->mu);
    return 0;
}

static int mock_be_reap_urb(void *vctx, void *dev_ctx,
                            void **out_tag, int *out_status, size_t *out_actual_len) {
    (void)vctx;
    struct mock_vtty_dev *d = (struct mock_vtty_dev *)dev_ctx;
    pthread_mutex_lock(&d->mu);
    for (size_t i = 0U; i < 8U; i++) {
        if (d->urbs[i].active && d->urbs[i].completed) {
            *out_tag = d->urbs[i].tag;
            *out_status = d->urbs[i].status;
            *out_actual_len = d->urbs[i].actual_len;
            d->urbs[i].active = false;
            d->urbs[i].completed = false;
            pthread_mutex_unlock(&d->mu);
            return 1;
        }
    }
    /* Drain notify pipe once no more completed URBs remain */
    if (d->notify_pipe[0] >= 0) {
        uint8_t drain[32];
        while (read(d->notify_pipe[0], drain, sizeof(drain)) > 0) {}
    }
    pthread_mutex_unlock(&d->mu);
    return 0;
}

static int mock_be_modem_status(void *vctx, void *dev_ctx, uint32_t *bits_out) {
    (void)vctx;
    struct mock_vtty_dev *d = (struct mock_vtty_dev *)dev_ctx;
    pthread_mutex_lock(&d->mu);
    *bits_out = d->modem_status_bits;
    pthread_mutex_unlock(&d->mu);
    return 0;
}

/* -------------------------------------------------------------------------
 * Mock usb.sock Uevent Server (VUSB_OP_SUBSCRIBE_UEVENT)
 * ------------------------------------------------------------------------- */

struct mock_uevent_srv {
    int listen_fd;
    int sub_fd;
    volatile int stop;
    pthread_mutex_t mu;
};

static void *mock_uevent_thread(void *arg) {
    struct mock_uevent_srv *s = (struct mock_uevent_srv *)arg;
    while (!s->stop) {
        struct pollfd pfd = { s->listen_fd, POLLIN, 0 };
        if (poll(&pfd, 1, 50) <= 0) continue;
        int cfd = accept(s->listen_fd, NULL, NULL);
        if (cfd < 0) continue;
        struct vusb_ctl_req req;
        ssize_t n = recv(cfd, &req, sizeof(req), 0);
        if (n == (ssize_t)sizeof(req) && req.magic == VUSB_CTL_MAGIC &&
            req.op == VUSB_OP_SUBSCRIBE_UEVENT) {
            struct vusb_ctl_resp resp;
            memset(&resp, 0, sizeof(resp));
            resp.magic = VUSB_CTL_MAGIC;
            resp.version = VUSB_PROTO_VER;
            resp.err = 0;
            ssize_t w = send(cfd, &resp, sizeof(resp), MSG_NOSIGNAL);
            (void)w;
            pthread_mutex_lock(&s->mu);
            if (s->sub_fd >= 0) close(s->sub_fd);
            s->sub_fd = cfd;
            pthread_mutex_unlock(&s->mu);
        } else {
            close(cfd);
        }
    }
    return NULL;
}

static void mock_uevent_push(struct mock_uevent_srv *s, const char *ev) {
    for (int tries = 0; tries < 40; tries++) {
        pthread_mutex_lock(&s->mu);
        int fd = s->sub_fd;
        if (fd >= 0) {
            ssize_t w = send(fd, ev, strlen(ev) + 1U, MSG_NOSIGNAL);
            (void)w;
            pthread_mutex_unlock(&s->mu);
            return;
        }
        pthread_mutex_unlock(&s->mu);
        sleep_ms(10U);
    }
    check(false, "mock uevent subscriber never connected");
}

/* -------------------------------------------------------------------------
 * Client Protocol Helpers (AF_UNIX abstract data socket + ctl RPC)
 * ------------------------------------------------------------------------- */

static int vtty_test_open_data(
        const char *vtty_dir,
        char kind_ch,
        unsigned int idx,
        char rw_ch,
        uint64_t cookie,
        struct vtty_open_ack *ack_out) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    check(fd >= 0, "create client data socket");

    struct sockaddr_un local;
    memset(&local, 0, sizeof(local));
    local.sun_family = AF_UNIX;
    local.sun_path[0] = '\0';
    int n = snprintf(&local.sun_path[1], sizeof(local.sun_path) - 1U,
                     "oxtt:%c%u%c:%016llx", kind_ch, idx, rw_ch,
                     (unsigned long long)cookie);
    socklen_t local_len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1U + (size_t)n);
    check(bind(fd, (struct sockaddr *)&local, local_len) == 0, "bind abstract oxtt addr");

    struct sockaddr_un remote;
    memset(&remote, 0, sizeof(remote));
    remote.sun_family = AF_UNIX;
    char dpath[PATH_MAX];
    check(vtty_join2(dpath, sizeof(dpath), vtty_dir, "data") == 0, "join data path");
    size_t dlen = strlen(dpath);
    check(dlen < sizeof(remote.sun_path), "data socket path fits sun_path");
    memcpy(remote.sun_path, dpath, dlen + 1U);
    check(connect(fd, (struct sockaddr *)&remote, sizeof(remote)) == 0, "connect data socket");

    struct vtty_open_ack ack;
    memset(&ack, 0, sizeof(ack));
    size_t got = 0U;
    uint8_t *p = (uint8_t *)&ack;
    while (got < sizeof(ack)) {
        struct pollfd pfd = { fd, POLLIN, 0 };
        check(poll(&pfd, 1, 2000) == 1, "wait for 8B open_ack");
        ssize_t r = recv(fd, p + got, sizeof(ack) - got, 0);
        check(r > 0, "read 8B open_ack");
        got += (size_t)r;
    }
    *ack_out = ack;
    if (ack.err != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int32_t vtty_test_ctl_rpc(
        const char *vtty_dir,
        uint8_t kind,
        uint8_t port_idx,
        uint64_t cookie,
        uint32_t cmd,
        uint64_t raw_arg,
        const void *in_buf,
        uint32_t in_len,
        void *out_buf,
        uint32_t out_cap,
        uint32_t *out_len_out) {
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    check(fd >= 0, "create ctl socket");

    struct sockaddr_un remote;
    memset(&remote, 0, sizeof(remote));
    remote.sun_family = AF_UNIX;
    char cpath[PATH_MAX];
    check(vtty_join2(cpath, sizeof(cpath), vtty_dir, "ctl") == 0, "join ctl path");
    size_t clen = strlen(cpath);
    check(clen < sizeof(remote.sun_path), "ctl socket path fits sun_path");
    memcpy(remote.sun_path, cpath, clen + 1U);
    check(connect(fd, (struct sockaddr *)&remote, sizeof(remote)) == 0, "connect ctl socket");

    uint8_t sbuf[sizeof(struct vtty_ctl_req) + VTTY_MAX_PAYLOAD];
    struct vtty_ctl_req req;
    memset(&req, 0, sizeof(req));
    req.magic = VTTY_MAGIC;
    req.version = VTTY_PROTO_VER;
    req.kind = kind;
    req.port_idx = port_idx;
    req.cookie = cookie;
    req.cmd = cmd;
    req.in_len = in_len;
    req.out_cap = out_cap;
    req.flags = VTTY_REQ_F_WRITABLE;
    req.raw_arg = raw_arg;
    memcpy(sbuf, &req, sizeof(req));
    if (in_len > 0U && in_buf) memcpy(sbuf + sizeof(req), in_buf, in_len);

    check(send(fd, sbuf, sizeof(req) + in_len, MSG_NOSIGNAL) == (ssize_t)(sizeof(req) + in_len),
          "send ctl req");

    struct pollfd pfd = { fd, POLLIN, 0 };
    check(poll(&pfd, 1, 5000) == 1, "wait for ctl resp");

    uint8_t rbuf[sizeof(struct vtty_ctl_resp) + VTTY_MAX_PAYLOAD];
    ssize_t n = recv(fd, rbuf, sizeof(rbuf), 0);
    close(fd);
    check(n >= (ssize_t)sizeof(struct vtty_ctl_resp), "recv ctl resp");

    struct vtty_ctl_resp resp;
    memcpy(&resp, rbuf, sizeof(resp));
    check(resp.magic == VTTY_MAGIC, "ctl resp magic");
    check((size_t)n == sizeof(resp) + (size_t)resp.out_len, "ctl resp exact length");
    if (out_len_out) *out_len_out = resp.out_len;
    if (resp.out_len > 0U && out_buf && resp.out_len <= out_cap) {
        memcpy(out_buf, rbuf + sizeof(resp), resp.out_len);
    }
    return resp.ret;
}

/* -------------------------------------------------------------------------
 * Subprocess Helper for Multi-Call & SIGTERM Tests
 * ------------------------------------------------------------------------- */

struct subproc_res {
    int exit_code;
    char out[4096];
    char err[4096];
};

static struct subproc_res run_exec(const char *bin, char *const argv[]) {
    struct subproc_res r;
    memset(&r, 0, sizeof(r));
    r.exit_code = -1;

    int op[2], ep[2];
    check(pipe(op) == 0 && pipe(ep) == 0, "subproc pipes");
    pid_t pid = fork();
    check(pid >= 0, "fork");
    if (pid == 0) {
        close(op[0]); close(ep[0]);
        dup2(op[1], STDOUT_FILENO);
        dup2(ep[1], STDERR_FILENO);
        close(op[1]); close(ep[1]);
        execv(bin, argv);
        _exit(127);
    }
    close(op[1]); close(ep[1]);
    size_t pos = 0;
    while (pos + 1U < sizeof(r.out)) {
        ssize_t n = read(op[0], r.out + pos, sizeof(r.out) - 1U - pos);
        if (n <= 0) break;
        pos += (size_t)n;
    }
    r.out[pos] = '\0';
    pos = 0;
    while (pos + 1U < sizeof(r.err)) {
        ssize_t n = read(ep[0], r.err + pos, sizeof(r.err) - 1U - pos);
        if (n <= 0) break;
        pos += (size_t)n;
    }
    r.err[pos] = '\0';
    close(op[0]); close(ep[0]);
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    if (WIFEXITED(st)) r.exit_code = WEXITSTATUS(st);
    return r;
}

/* -------------------------------------------------------------------------
 * Test 1: Multi-Call Binary Dispatch + SIGTERM Clean Shutdown
 * ------------------------------------------------------------------------- */

static void test_multicall_and_sigterm(void) {
    /* 1a. Explicit subcommand & aliases */
    {
        char *a1[] = { "oronix-usb-tools", "--version", NULL };
        struct subproc_res r1 = run_exec("./oronix-usb-tools", a1);
        check(r1.exit_code == 0 && strstr(r1.out, "oronix-usb-tools") != NULL,
              "oronix-usb-tools --version");

        char *a2[] = { "oronix-usb-tools", "oronix-usb", "--version", NULL };
        struct subproc_res r2 = run_exec("./oronix-usb-tools", a2);
        check(r2.exit_code == 0 && strstr(r2.out, "oronix-usb 1.0.0") != NULL,
              "multicall oronix-usb applet");

        char *a3[] = { "oronix-usb-tools", "usb", "--version", NULL };
        struct subproc_res r3 = run_exec("./oronix-usb-tools", a3);
        check(r3.exit_code == 0 && strstr(r3.out, "oronix-usb 1.0.0") != NULL,
              "multicall usb alias");

        char *a4[] = { "oronix-usb-tools", "oronix-usb-serial", "--version", NULL };
        struct subproc_res r4 = run_exec("./oronix-usb-tools", a4);
        check(r4.exit_code == 0 && strstr(r4.out, "oronix-usb-serial 1.0.0") != NULL,
              "multicall oronix-usb-serial applet");

        char *a5[] = { "oronix-usb-tools", "serial", "--help", NULL };
        struct subproc_res r5 = run_exec("./oronix-usb-tools", a5);
        check(r5.exit_code == 0 && strstr(r5.out, "--vtty-daemon") != NULL,
              "multicall serial --help mentions --vtty-daemon");

        char *a6[] = { "oronix-usb-tools", "oronix-usb-flash", "--version", NULL };
        struct subproc_res r6 = run_exec("./oronix-usb-tools", a6);
        check(r6.exit_code == 0 && strstr(r6.out, "oronix-usb-flash 1.0.0") != NULL,
              "multicall oronix-usb-flash applet");

        char *a7[] = { "oronix-usb-tools", "flash", "--version", NULL };
        struct subproc_res r7 = run_exec("./oronix-usb-tools", a7);
        check(r7.exit_code == 0 && strstr(r7.out, "oronix-usb-flash 1.0.0") != NULL,
              "multicall flash alias");

        char *a8[] = { "oronix-usb-tools", "bogus", NULL };
        struct subproc_res r8 = run_exec("./oronix-usb-tools", a8);
        check(r8.exit_code == 2, "multicall unknown applet exits 2");
    }

    /* 1b. Symlink basename(argv[0]) dispatch */
    char tmp_dir[] = "/tmp/oronix-mc-XXXXXX";
    check(mkdtemp(tmp_dir) != NULL, "mkdtemp for multicall symlinks");
    char real_bin[PATH_MAX];
    check(realpath("./oronix-usb-tools", real_bin) != NULL, "realpath oronix-usb-tools");

    const char *applets[3] = { "oronix-usb", "oronix-usb-serial", "oronix-usb-flash" };
    for (int i = 0; i < 3; i++) {
        char linkp[PATH_MAX];
        check(vtty_join2(linkp, sizeof(linkp), tmp_dir, applets[i]) == 0, "join symlink");
        check(symlink(real_bin, linkp) == 0, "create applet symlink");
        char *av[] = { linkp, "--version", NULL };
        struct subproc_res r = run_exec(linkp, av);
        check(r.exit_code == 0 && strstr(r.out, applets[i]) != NULL,
              "basename symlink dispatches to applet");
        (void)unlink(linkp);
    }

    /* 1c. Live SIGTERM clean exit & cleanup */
    char vtty_dir[PATH_MAX], empty_sys[PATH_MAX];
    check(vtty_join2(vtty_dir, sizeof(vtty_dir), tmp_dir, "vtty") == 0, "join vtty");
    check(vtty_join2(empty_sys, sizeof(empty_sys), tmp_dir, "sys") == 0, "join sys");
    check(mkdir(vtty_dir, 0755) == 0 && mkdir(empty_sys, 0755) == 0, "mkdir sigterm dirs");

    pid_t pid = fork();
    check(pid >= 0, "fork daemon");
    if (pid == 0) {
        char *av[] = {
            "oronix-usb-tools", "oronix-usb-serial",
            "--vtty-daemon", vtty_dir,
            "--sys-usb", empty_sys,
            "--usb-sock", "",
            NULL
        };
        execv("./oronix-usb-tools", av);
        _exit(127);
    }

    char ctl_p[PATH_MAX], data_p[PATH_MAX];
    check(vtty_join2(ctl_p, sizeof(ctl_p), vtty_dir, "ctl") == 0, "join ctl");
    check(vtty_join2(data_p, sizeof(data_p), vtty_dir, "data") == 0, "join data");
    bool bound = false;
    for (int t = 0; t < 100; t++) {
        if (access(ctl_p, F_OK) == 0 && access(data_p, F_OK) == 0) {
            bound = true;
            break;
        }
        sleep_ms(10U);
    }
    check(bound, "daemon created ctl & data sockets");
    char dev_view_p[PATH_MAX];
    struct stat dv_st;
    check(vtty_join2(dev_view_p, sizeof(dev_view_p), vtty_dir, "dev-view") == 0, "join dev-view");
    check(lstat(dev_view_p, &dv_st) != 0 && errno == ENOENT,
          "dev-view absent when 0 active virtual serial ports exist");

    check(kill(pid, SIGTERM) == 0, "send SIGTERM to vtty-daemon");
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    check(WIFEXITED(st) && WEXITSTATUS(st) == 0, "daemon exited 0 on SIGTERM");
    check(access(ctl_p, F_OK) != 0 && access(data_p, F_OK) != 0,
          "daemon cleaned ctl & data sockets on SIGTERM");

    vtty_remove_tree_children(tmp_dir);
    (void)rmdir(tmp_dir);
}

/* -------------------------------------------------------------------------
 * Test 2: Chip Classification & Peer Address Parsing
 * ------------------------------------------------------------------------- */

static void test_classification_and_peer_addr(void) {
    struct desc_builder b;
    struct usb_parsed_desc pd;
    struct vtty_probed_port ports[8];
    struct usb_serial_device_cfg cfg;

    /* 2a. ESP32-S3 composite CDC+JTAG -> 1 ttyACM port on if0/if1 (JTAG if2 ignored) */
    build_esp32s3_desc(&b);
    check(usb_parse_descriptors(b.buf, b.len, &pd) == 0 && pd.config_value == 1U, "parse ESP32-S3");
    check(vtty_enumerate_device_ports(&pd, ports, 8U) == 1U, "ESP32-S3 yields exactly 1 serial port");
    check(ports[0].kind == VTTY_KIND_ACM && ports[0].cfg.driver == DRV_CDC &&
          ports[0].cfg.ctrl_iface == 0 && ports[0].cfg.data_iface == 1,
          "ESP32-S3 maps to ttyACM on if0/if1");

    /* 2b. WCH CH343 (1a86:55d3) CDC mode -> ttyACM */
    build_ch343_cdc_desc(&b);
    check(usb_parse_descriptors(b.buf, b.len, &pd) == 0, "parse CH343 CDC");
    check(usb_serial_probe_device(&pd, DRV_AUTO, -1, &cfg) == 0 && cfg.driver == DRV_CDC,
          "probe CH343 1a86:55d3 CDC prefers DRV_CDC");
    check(vtty_enumerate_device_ports(&pd, ports, 8U) == 1U &&
          ports[0].kind == VTTY_KIND_ACM && ports[0].cfg.driver == DRV_CDC,
          "CH343 CDC classified as ttyACM");

    /* 2c. WCH CH343 (1a86:55d3) pure vendor mode -> ttyUSB (DRV_CH340 fallback) */
    build_ch343_vendor_desc(&b);
    check(usb_parse_descriptors(b.buf, b.len, &pd) == 0, "parse CH343 vendor");
    check(usb_serial_probe_device(&pd, DRV_AUTO, -1, &cfg) == 0 && cfg.driver == DRV_CH340,
          "probe CH343 1a86:55d3 vendor falls back to DRV_CH340");
    check(vtty_enumerate_device_ports(&pd, ports, 8U) == 1U &&
          ports[0].kind == VTTY_KIND_USB && ports[0].cfg.driver == DRV_CH340,
          "CH343 vendor classified as ttyUSB");

    /* 2d. CH340, CP2102, FT232R, PL2303, PL2303G */
    build_ch340_desc(&b);
    check(usb_parse_descriptors(b.buf, b.len, &pd) == 0 &&
          vtty_enumerate_device_ports(&pd, ports, 8U) == 1U &&
          ports[0].kind == VTTY_KIND_USB && ports[0].cfg.driver == DRV_CH340, "CH340 -> ttyUSB");

    build_cp2102_desc(&b);
    check(usb_parse_descriptors(b.buf, b.len, &pd) == 0 &&
          vtty_enumerate_device_ports(&pd, ports, 8U) == 1U &&
          ports[0].kind == VTTY_KIND_USB && ports[0].cfg.driver == DRV_CP210X, "CP2102 -> ttyUSB");

    build_ft232r_desc(&b);
    check(usb_parse_descriptors(b.buf, b.len, &pd) == 0 &&
          vtty_enumerate_device_ports(&pd, ports, 8U) == 1U &&
          ports[0].kind == VTTY_KIND_USB && ports[0].cfg.driver == DRV_FTDI, "FT232R -> ttyUSB");

    build_pl2303_desc(&b, 0x2303U);
    check(usb_parse_descriptors(b.buf, b.len, &pd) == 0 &&
          vtty_enumerate_device_ports(&pd, ports, 8U) == 1U &&
          ports[0].kind == VTTY_KIND_USB && ports[0].cfg.driver == DRV_PL2303 &&
          !ports[0].cfg.pl2303_is_hxn, "PL2303 -> ttyUSB");

    build_pl2303_desc(&b, 0x23A3U);
    check(usb_parse_descriptors(b.buf, b.len, &pd) == 0 &&
          vtty_enumerate_device_ports(&pd, ports, 8U) == 1U &&
          ports[0].kind == VTTY_KIND_USB && ports[0].cfg.driver == DRV_PL2303 &&
          ports[0].cfg.pl2303_is_hxn, "PL2303G HXN -> ttyUSB");

    /* 2e. Non-serial HID device produces 0 ports */
    db_init_device(&b, 0x046DU, 0xC52BU, 0x00U);
    db_add_iface(&b, 0, 0, 0x03, 0x01, 0x01);
    db_add_ep(&b, 0x81, 0x03, 8);
    check(usb_parse_descriptors(b.buf, b.len, &pd) == 0 &&
          vtty_enumerate_device_ports(&pd, ports, 8U) == 0U, "HID device yields 0 serial ports");

    /* 2f. Abstract peer address parser */
    struct sockaddr_un su;
    uint8_t kind = 0, idx = 0;
    bool wr = false;
    uint64_t ck = 0;

    memset(&su, 0, sizeof(su));
    su.sun_family = AF_UNIX;
    const char *ok1 = "oxtt:a0w:00001234000000ab";
    memcpy(&su.sun_path[1], ok1, strlen(ok1));
    check(vtty_parse_peer_addr(&su, (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1U + strlen(ok1)),
                               &kind, &idx, &wr, &ck) &&
          kind == VTTY_KIND_ACM && idx == 0U && wr && ck == 0x00001234000000abULL,
          "parse valid a0w peer addr");

    const char *ok2 = "oxtt:u15r:fedcba9876543210";
    memset(&su, 0, sizeof(su)); su.sun_family = AF_UNIX;
    memcpy(&su.sun_path[1], ok2, strlen(ok2));
    check(vtty_parse_peer_addr(&su, (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1U + strlen(ok2)),
                               &kind, &idx, &wr, &ck) &&
          kind == VTTY_KIND_USB && idx == 15U && !wr && ck == 0xfedcba9876543210ULL,
          "parse valid u15r peer addr");

    const char *bad_addrs[] = {
        "oxtt:a00w:0000000000000001", /* leading zero */
        "oxtt:a16w:0000000000000001", /* out of range */
        "oxtt:x0w:0000000000000001",  /* bad kind */
        "oxtt:a0x:0000000000000001",  /* bad rw */
        "oxtt:a0w:000000000000000g",  /* bad hex */
        "oxtt:a0w:000000000000001",   /* short hex */
        "oxvd:a0w:0000000000000001"   /* wrong prefix */
    };
    for (size_t i = 0U; i < sizeof(bad_addrs) / sizeof(bad_addrs[0]); i++) {
        memset(&su, 0, sizeof(su)); su.sun_family = AF_UNIX;
        memcpy(&su.sun_path[1], bad_addrs[i], strlen(bad_addrs[i]));
        check(!vtty_parse_peer_addr(&su,
            (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1U + strlen(bad_addrs[i])),
            &kind, &idx, &wr, &ck), "reject malformed peer addr");
    }
}

/* -------------------------------------------------------------------------
 * Async Helper Thread for Blocking RPC Tests (TCSBRK drain & blocking FLOCK)
 * ------------------------------------------------------------------------- */

struct async_rpc_arg {
    const char *vtty_dir;
    uint8_t  kind;
    uint8_t  port_idx;
    uint64_t cookie;
    uint32_t cmd;
    uint64_t raw_arg;
    uint8_t  in_buf[VTTY_MAX_PAYLOAD];
    uint32_t in_len;
    volatile int done;
    int32_t  ret;
};

static void *async_rpc_thread(void *arg) {
    struct async_rpc_arg *a = (struct async_rpc_arg *)arg;
    a->ret = vtty_test_ctl_rpc(a->vtty_dir, a->kind, a->port_idx, a->cookie,
                               a->cmd, a->raw_arg,
                               a->in_len ? a->in_buf : NULL, a->in_len,
                               NULL, 0U, NULL);
    a->done = 1;
    return NULL;
}

/* -------------------------------------------------------------------------
 * Test 3, 4, 5: Live Daemon E2E (SysFS, Lazy Claim, Full Wire Protocol, Hotplug)
 * ------------------------------------------------------------------------- */

struct daemon_thread_arg {
    struct vtty_daemon_opts opts;
    int rc;
};

static void *daemon_runner_thread(void *arg) {
    struct daemon_thread_arg *a = (struct daemon_thread_arg *)arg;
    a->rc = run_vtty_daemon(&a->opts);
    return NULL;
}

static void test_live_vtty_daemon_e2e(void) {
    char tmp_root[] = "/tmp/oronix-vtty-e2e-XXXXXX";
    check(mkdtemp(tmp_root) != NULL, "mkdtemp e2e");

    char vtty_dir[PATH_MAX], sys_root[PATH_MAX], sys_usb[PATH_MAX], virt_usb[PATH_MAX];
    char dev_root[PATH_MAX], usb_sock[PATH_MAX], p[PATH_MAX];
    check(vtty_join2(vtty_dir, sizeof(vtty_dir), tmp_root, "vtty") == 0, "j");
    check(vtty_join2(sys_root, sizeof(sys_root), tmp_root, "sys") == 0, "j");
    check(vtty_join2(sys_usb, sizeof(sys_usb), sys_root, "bus/usb/devices") == 0, "j");
    check(vtty_join2(virt_usb, sizeof(virt_usb), sys_root, "devices/virtual/usb") == 0, "j");
    check(vtty_join2(dev_root, sizeof(dev_root), tmp_root, "dev_root") == 0, "j");
    check(vtty_join2(usb_sock, sizeof(usb_sock), tmp_root, "usb.sock") == 0, "j");

    /* Build synthetic /dev fixture to test real /dev snapshot into dev-view */
    check(vtty_mkdir_p(dev_root, 0755) == 0, "mkdir dev_root");
    check(vtty_join2(p, sizeof(p), dev_root, "dri") == 0 && vtty_mkdir_p(p, 0755) == 0, "mkdir dev_root/dri");
    check(vtty_join2(p, sizeof(p), dev_root, "input") == 0 && vtty_mkdir_p(p, 0755) == 0, "mkdir dev_root/input");
    check(vtty_join2(p, sizeof(p), dev_root, "hidraw0") == 0, "j"); write_file_str(p, "");
    check(vtty_join2(p, sizeof(p), dev_root, "custom_gpu0") == 0, "j"); write_file_str(p, "");
    check(vtty_join2(p, sizeof(p), dev_root, "rtc") == 0 && symlink("rtc0", p) == 0, "symlink dev_root/rtc");
    /* Bogus host ttyACM9 / ttyUSB9 must be filtered out of dev-view snapshot */
    check(vtty_join2(p, sizeof(p), dev_root, "ttyACM9") == 0, "j"); write_file_str(p, "");
    check(vtty_join2(p, sizeof(p), dev_root, "ttyUSB9") == 0, "j"); write_file_str(p, "");

    /* Build synthetic sysfs directories */
    check(vtty_mkdir_p(vtty_dir, 0755) == 0, "mkdir vtty");
    check(vtty_mkdir_p(sys_root, 0755) == 0, "mkdir sys");
    check(vtty_join2(p, sizeof(p), sys_root, "devices") == 0 && vtty_mkdir_p(p, 0755) == 0, "m");
    check(vtty_join2(p, sizeof(p), sys_root, "devices/virtual") == 0 && vtty_mkdir_p(p, 0755) == 0, "m");
    check(vtty_mkdir_p(virt_usb, 0755) == 0, "mkdir virt_usb");
    check(vtty_join2(p, sizeof(p), sys_root, "bus") == 0 && vtty_mkdir_p(p, 0755) == 0, "m");
    check(vtty_join2(p, sizeof(p), sys_root, "bus/usb") == 0 && vtty_mkdir_p(p, 0755) == 0, "m");
    check(vtty_mkdir_p(sys_usb, 0755) == 0, "mkdir sys_usb");

    struct desc_builder esp_desc, ftdi_desc, ch343_desc, ard_desc;
    build_esp32s3_desc(&esp_desc);
    build_ft232r_desc(&ftdi_desc);
    build_ch343_vendor_desc(&ch343_desc);
    build_arduino_cdc_desc(&ard_desc);

    add_sysfs_usb_device(sys_root, 1, 2, &esp_desc, "303a\n", "1001\n",
                         "ESPS3-001\n", "Espressif\n", "USB JTAG/serial debug unit\n", 0);
    add_sysfs_usb_device(sys_root, 1, 4, &ftdi_desc, "0403\n", "6001\n",
                         "FT-999\n", "FTDI\n", "FT232R USB UART\n", 0);
    add_sysfs_usb_device(sys_root, 1, 5, &ch343_desc, "1a86\n", "55d3\n",
                         "CH343V-1\n", "WCH\n", "USB Single Serial\n", 0);

    /* Start mock usb.sock uevent server */
    struct mock_uevent_srv usrv;
    memset(&usrv, 0, sizeof(usrv));
    usrv.sub_fd = -1;
    pthread_mutex_init(&usrv.mu, NULL);
    usrv.listen_fd = vtty_bind_unix_socket(usb_sock, SOCK_SEQPACKET);
    check(usrv.listen_fd >= 0, "bind mock usb.sock");
    pthread_t uevent_th;
    check(pthread_create(&uevent_th, NULL, mock_uevent_thread, &usrv) == 0, "start uevent srv");

    /* Prepare mock async USB backend */
    struct mock_vtty_backend_ctx bctx;
    memset(&bctx, 0, sizeof(bctx));
    pthread_mutex_init(&bctx.mu, NULL);
    struct mock_vtty_dev *esp_dev = mock_backend_register(&bctx, 1, 2);
    esp_dev->modem_status_bits = VTTY_TIOCM_CTS | VTTY_TIOCM_DSR;
    struct mock_vtty_dev *ftdi_dev = mock_backend_register(&bctx, 1, 4);
    (void)mock_backend_register(&bctx, 1, 5);
    (void)mock_backend_register(&bctx, 1, 7); /* Arduino hotplug later */
    (void)mock_backend_register(&bctx, 1, 9); /* ESP32-S3 replugged devnum */

    struct vtty_usb_backend be;
    memset(&be, 0, sizeof(be));
    be.ctx = &bctx;
    be.open_dev = mock_be_open;
    be.close_dev = mock_be_close;
    be.fill_transport = mock_be_fill_transport;
    be.submit_rx = mock_be_submit_rx;
    be.submit_tx = mock_be_submit_tx;
    be.discard_all = mock_be_discard_all;
    be.reap_urb = mock_be_reap_urb;
    be.get_modem_status = mock_be_modem_status;

    volatile int stop_daemon = 0;
    volatile int ready_daemon = 0;
    struct daemon_thread_arg darg;
    memset(&darg, 0, sizeof(darg));
    darg.opts.vtty_dir = vtty_dir;
    darg.opts.usb_sock_path = usb_sock;
    darg.opts.sys_usb_dir = sys_usb;
    darg.opts.sys_usb_link_base = virt_usb;
    darg.opts.dev_root = dev_root;
    darg.opts.grace_ms = 10000ULL;
    darg.opts.rescan_ms = 50ULL;
    darg.opts.backend = &be;
    darg.opts.ext_stop = &stop_daemon;
    darg.opts.ready_flag = &ready_daemon;

    pthread_t daemon_th;
    check(pthread_create(&daemon_th, NULL, daemon_runner_thread, &darg) == 0, "start vtty daemon");
    for (int t = 0; t < 200 && !ready_daemon; t++) sleep_ms(10U);
    check(ready_daemon == 1, "vtty daemon signaled ready");

    /* --- 3. Verify zero usbfs open on scan + atomic topology + pyserial SysFS realpath --- */
    check(bctx.total_opens == 0, "NEVER opens usbfs FD during sysfs enumeration");

    check(vtty_join3(p, sizeof(p), vtty_dir, "dev", "ttyACM0") == 0 && access(p, F_OK) == 0, "dev/ttyACM0 exists");
    check(vtty_join3(p, sizeof(p), vtty_dir, "dev", "ttyUSB0") == 0 && access(p, F_OK) == 0, "dev/ttyUSB0 exists");
    check(vtty_join3(p, sizeof(p), vtty_dir, "dev", "ttyUSB1") == 0 && access(p, F_OK) == 0, "dev/ttyUSB1 exists");

    const char *dev_view_expected[] = {
        "null", "zero", "full", "random", "urandom", "tty", "ptmx",
        "pts", "shm", "fd", "stdin", "stdout", "stderr", "bus",
        "dri", "input", "hidraw0", "custom_gpu0", "rtc",
        "ttyACM0", "ttyUSB0", "ttyUSB1"
    };
    for (size_t i = 0U; i < sizeof(dev_view_expected) / sizeof(dev_view_expected[0]); i++) {
        struct stat st;
        check(vtty_join3(p, sizeof(p), vtty_dir, "dev-view", dev_view_expected[i]) == 0 &&
              lstat(p, &st) == 0, "dev-view entry present");
    }
    {
        struct stat st;
        check(vtty_join3(p, sizeof(p), vtty_dir, "dev-view", "dri") == 0 &&
              lstat(p, &st) == 0 && S_ISDIR(st.st_mode), "dev-view/dri is directory");
        check(vtty_join3(p, sizeof(p), vtty_dir, "dev-view", "input") == 0 &&
              lstat(p, &st) == 0 && S_ISDIR(st.st_mode), "dev-view/input is directory");
        char rtc_target[64];
        check(vtty_join3(p, sizeof(p), vtty_dir, "dev-view", "rtc") == 0 &&
              lstat(p, &st) == 0 && S_ISLNK(st.st_mode), "dev-view/rtc is symlink");
        ssize_t rrl = readlink(p, rtc_target, sizeof(rtc_target) - 1U);
        check(rrl == 4 && memcmp(rtc_target, "rtc0", 4) == 0, "dev-view/rtc preserves symlink target");
        check(vtty_join3(p, sizeof(p), vtty_dir, "dev-view", "ttyACM9") == 0 &&
              lstat(p, &st) != 0 && errno == ENOENT, "dev-view excludes host ttyACM9");
        check(vtty_join3(p, sizeof(p), vtty_dir, "dev-view", "ttyUSB9") == 0 &&
              lstat(p, &st) != 0 && errno == ENOENT, "dev-view excludes host ttyUSB9");
    }

    char txt[1024];
    check(vtty_join3(p, sizeof(p), vtty_dir, "sys-class-tty", "ttyACM0/dev") == 0 &&
          read_file_str(p, txt, sizeof(txt)) && strcmp(txt, "166:0\n") == 0, "ttyACM0/dev == 166:0");
    check(vtty_join3(p, sizeof(p), vtty_dir, "sys-class-tty", "ttyACM0/uevent") == 0 &&
          read_file_str(p, txt, sizeof(txt)) &&
          strcmp(txt, "MAJOR=166\nMINOR=0\nDEVNAME=ttyACM0\n") == 0, "ttyACM0/uevent exact");

    char link_buf[PATH_MAX], real_buf[PATH_MAX];
    check(vtty_join3(p, sizeof(p), vtty_dir, "sys-class-tty", "ttyACM0/subsystem") == 0, "j");
    ssize_t rl = readlink(p, link_buf, sizeof(link_buf) - 1U);
    check(rl > 0, "readlink subsystem");
    link_buf[rl] = '\0';
    check(strcmp(link_buf, "/sys/class/tty") == 0, "subsystem -> /sys/class/tty");

    /* pyserial SysFS realpath traversal: realpath(ttyACM0/device) -> dirname -> idVendor/idProduct/serial */
    check(vtty_join3(p, sizeof(p), vtty_dir, "sys-class-tty", "ttyACM0/device") == 0, "j");
    check(realpath(p, real_buf) != NULL, "realpath(ttyACM0/device) resolves");
    char exp_if[PATH_MAX];
    check(vtty_join2(exp_if, sizeof(exp_if), virt_usb, "1-2/1-2:1.0") == 0, "j");
    check(strcmp(real_buf, exp_if) == 0, "realpath matches 1-2/1-2:1.0");
    char subsys_p[PATH_MAX], subsys_real[PATH_MAX];
    check(vtty_join2(subsys_p, sizeof(subsys_p), real_buf, "subsystem") == 0 &&
          realpath(subsys_p, subsys_real) != NULL, "interface subsystem resolves");
    const char *sub_base = strrchr(subsys_real, '/');
    check(sub_base && strcmp(sub_base + 1, "usb") == 0, "pyserial detects subsystem == usb");
    char *slash = strrchr(real_buf, '/');
    check(slash != NULL, "dirname of interface");
    *slash = '\0'; /* usb_device_path = .../1-2 */
    check(vtty_join2(p, sizeof(p), real_buf, "idVendor") == 0 &&
          read_file_str(p, txt, sizeof(txt)) && strncmp(txt, "303a", 4) == 0, "pyserial reads idVendor=303a");
    check(vtty_join2(p, sizeof(p), real_buf, "serial") == 0 &&
          read_file_str(p, txt, sizeof(txt)) && strncmp(txt, "ESPS3-001", 9) == 0, "pyserial reads serial");

    check(vtty_join3(p, sizeof(p), vtty_dir, "sys-dev-char", "166:0") == 0, "j");
    rl = readlink(p, link_buf, sizeof(link_buf) - 1U);
    check(rl > 0, "readlink sys-dev-char/166:0");
    link_buf[rl] = '\0';
    check(strcmp(link_buf, "../../class/tty/ttyACM0") == 0, "166:0 -> ../../class/tty/ttyACM0");

    check(vtty_join3(p, sizeof(p), vtty_dir, "udev-data", "c166:0") == 0 &&
          read_file_str(p, txt, sizeof(txt)) &&
          strstr(txt, "E:ID_VENDOR_ID=303a\n") != NULL &&
          strstr(txt, "E:ID_MODEL_ID=1001\n") != NULL &&
          strstr(txt, "E:ID_SERIAL_SHORT=ESPS3-001\n") != NULL &&
          strstr(txt, "E:ID_BUS=usb\n") != NULL, "udev-data c166:0 exact");

    /* --- 3b. Lazy claim, per-interface isolation (JTAG untouched), release on last close --- */
    struct vtty_open_ack ack;
    int bad_fd = vtty_test_open_data(vtty_dir, 'a', 9, 'w', 0x99ULL, &ack);
    check(bad_fd < 0 && ack.magic == VTTY_MAGIC && ack.err == -ENODEV,
          "opening absent ttyACM9 returns -ENODEV in 8B open_ack");

    int c1 = vtty_test_open_data(vtty_dir, 'a', 0, 'w', 0x1001ULL, &ack);
    check(c1 >= 0 && ack.magic == VTTY_MAGIC && ack.err == 0, "open ttyACM0 succeeds");
    check(esp_dev->open_count == 1 && bctx.total_opens == 1, "lazy claim opened ESP32-S3 once");
    check(esp_dev->num_claimed == 2U &&
          esp_dev->claimed_ifaces[0] == 0 && esp_dev->claimed_ifaces[1] == 1,
          "ESP32-S3 claimed ONLY CDC ctrl(0) & data(1), never JTAG(2)");

    int c2 = vtty_test_open_data(vtty_dir, 'a', 0, 'w', 0x1002ULL, &ack);
    check(c2 >= 0 && ack.err == 0 && esp_dev->open_count == 1, "second open shares claimed USB");

    close(c1);
    sleep_ms(40U);
    check(esp_dev->close_count == 0, "USB remains open while second client active");
    close(c2);
    for (int t = 0; t < 40 && esp_dev->close_count == 0; t++) sleep_ms(10U);
    check(esp_dev->close_count == 1 && esp_dev->num_released == 2U,
          "USB interfaces released and FD closed on last client close");

    /* --- 4. Full Wire Protocol E2E on ttyACM0 (ESP32-S3) & ttyUSB0 (FTDI) --- */
    int acm_fd = vtty_test_open_data(vtty_dir, 'a', 0, 'w', 0x2001ULL, &ack);
    check(acm_fd >= 0 && ack.err == 0, "reopen ttyACM0");
    int ftdi_fd = vtty_test_open_data(vtty_dir, 'u', 0, 'w', 0x3001ULL, &ack);
    check(ftdi_fd >= 0 && ack.err == 0, "open ttyUSB0 (FTDI)");

    /* 4a. Bidirectional streaming + FTDI 2B status strip */
    const char *tx_msg = "AT+SYNC\r\n";
    check(send(acm_fd, tx_msg, strlen(tx_msg), MSG_NOSIGNAL) == (ssize_t)strlen(tx_msg), "tx ttyACM0");
    for (int t = 0; t < 40; t++) {
        pthread_mutex_lock(&esp_dev->mu);
        size_t l = esp_dev->tx_log_len;
        pthread_mutex_unlock(&esp_dev->mu);
        if (l >= strlen(tx_msg)) break;
        sleep_ms(10U);
    }
    pthread_mutex_lock(&esp_dev->mu);
    check(esp_dev->tx_log_len == strlen(tx_msg) &&
          memcmp(esp_dev->tx_log, tx_msg, strlen(tx_msg)) == 0, "ESP32-S3 received exact TX bytes");
    pthread_mutex_unlock(&esp_dev->mu);

    const uint8_t rx_esp[] = { 0xC0, 0x01, 0x08, 0xC0 };
    mock_dev_inject_rx(esp_dev, rx_esp, sizeof(rx_esp));
    uint8_t got_rx[64];
    struct pollfd rpfd = { acm_fd, POLLIN, 0 };
    check(poll(&rpfd, 1, 1000) == 1 && recv(acm_fd, got_rx, sizeof(got_rx), 0) == (ssize_t)sizeof(rx_esp) &&
          memcmp(got_rx, rx_esp, sizeof(rx_esp)) == 0, "client received exact RX bytes");

    /* FTDI status-only 2B + data packet with 2B status header */
    const uint8_t ftdi_pkt1[] = { 0x01, 0x60 };
    const uint8_t ftdi_pkt2[] = { 0x01, 0x60, 'F', 'T', 'D', 'I' };
    mock_dev_inject_rx(ftdi_dev, ftdi_pkt1, sizeof(ftdi_pkt1));
    sleep_ms(20U);
    mock_dev_inject_rx(ftdi_dev, ftdi_pkt2, sizeof(ftdi_pkt2));
    struct pollfd fpfd = { ftdi_fd, POLLIN, 0 };
    check(poll(&fpfd, 1, 1000) == 1 && recv(ftdi_fd, got_rx, sizeof(got_rx), 0) == 4 &&
          memcmp(got_rx, "FTDI", 4) == 0, "FTDI 2B status headers stripped cleanly");

    /* 4b. TCGETS2 / TCSETS2 (921600 & 74880 BOTHER) + TCGETS / TCSETS */
    struct vtty_termios2 t2;
    uint32_t olen = 0;
    check(vtty_test_ctl_rpc(vtty_dir, VTTY_KIND_ACM, 0, 0x2001ULL, VTTY_TCGETS2, 0,
                            NULL, 0, &t2, sizeof(t2), &olen) == 0 &&
          olen == sizeof(t2) && t2.c_ospeed == 115200U, "TCGETS2 returns initial 115200");

    t2.c_cflag = (t2.c_cflag & ~VTTY_CBAUD) | VTTY_BOTHER;
    t2.c_ispeed = 921600U;
    t2.c_ospeed = 921600U;
    check(vtty_test_ctl_rpc(vtty_dir, VTTY_KIND_ACM, 0, 0x2001ULL, VTTY_TCSETS2, 0,
                            &t2, sizeof(t2), NULL, 0, NULL) == 0, "TCSETS2 921600 succeeds");
    memset(&t2, 0, sizeof(t2));
    check(vtty_test_ctl_rpc(vtty_dir, VTTY_KIND_ACM, 0, 0x2001ULL, VTTY_TCGETS2, 0,
                            NULL, 0, &t2, sizeof(t2), &olen) == 0 &&
          t2.c_ospeed == 921600U, "TCGETS2 confirms 921600");

    /* Verify USB CDC SET_LINE_CODING packet carried 921600 LE (0x000E1000) */
    pthread_mutex_lock(&esp_dev->mu);
    check(esp_dev->num_ctrls > 0U, "CDC ctrl recorded");
    struct mock_ctrl_rec last_c = esp_dev->ctrls[esp_dev->num_ctrls - 1U];
    pthread_mutex_unlock(&esp_dev->mu);
    uint32_t sent_baud = (uint32_t)last_c.data[0] | ((uint32_t)last_c.data[1] << 8) |
                         ((uint32_t)last_c.data[2] << 16) | ((uint32_t)last_c.data[3] << 24);
    check(last_c.req == 0x20U && last_c.len == 7U && sent_baud == 921600U,
          "USB SET_LINE_CODING sent exact 921600");

    /* Arbitrary non-standard baud 74880 via BOTHER */
    t2.c_ispeed = 74880U;
    t2.c_ospeed = 74880U;
    check(vtty_test_ctl_rpc(vtty_dir, VTTY_KIND_ACM, 0, 0x2001ULL, VTTY_TCSETS2, 0,
                            &t2, sizeof(t2), NULL, 0, NULL) == 0, "TCSETS2 74880 succeeds");
    check(vtty_test_ctl_rpc(vtty_dir, VTTY_KIND_ACM, 0, 0x2001ULL, VTTY_TCGETS2, 0,
                            NULL, 0, &t2, sizeof(t2), &olen) == 0 &&
          t2.c_ospeed == 74880U, "TCGETS2 confirms 74880");

    /* Standard 36B TCSETS */
    struct vtty_termios t1;
    check(vtty_test_ctl_rpc(vtty_dir, VTTY_KIND_ACM, 0, 0x2001ULL, VTTY_TCGETS, 0,
                            NULL, 0, &t1, sizeof(t1), &olen) == 0 && olen == sizeof(t1), "TCGETS 36B");
    t1.c_cflag = VTTY_B115200 | VTTY_CS7 | VTTY_PARENB | VTTY_CSTOPB | VTTY_CREAD | VTTY_HUPCL;
    check(vtty_test_ctl_rpc(vtty_dir, VTTY_KIND_ACM, 0, 0x2001ULL, VTTY_TCSETS, 0,
                            &t1, sizeof(t1), NULL, 0, NULL) == 0, "TCSETS 115200 7E2");
    check(vtty_test_ctl_rpc(vtty_dir, VTTY_KIND_ACM, 0, 0x2001ULL, VTTY_TCGETS2, 0,
                            NULL, 0, &t2, sizeof(t2), &olen) == 0 && t2.c_ospeed == 115200U,
          "TCSETS updated c_ospeed to 115200");

    /* 4c. TIOCMGET / TIOCMSET (atomic DTR/RTS) / TIOCMBIS / TIOCMBIC */
    int32_t mbits = 0;
    check(vtty_test_ctl_rpc(vtty_dir, VTTY_KIND_ACM, 0, 0x2001ULL, VTTY_TIOCMGET, 0,
                            NULL, 0, &mbits, 4U, &olen) == 0 &&
          (mbits & (VTTY_TIOCM_DTR | VTTY_TIOCM_RTS | VTTY_TIOCM_CTS | VTTY_TIOCM_DSR)) ==
          (int32_t)(VTTY_TIOCM_DTR | VTTY_TIOCM_RTS | VTTY_TIOCM_CTS | VTTY_TIOCM_DSR),
          "TIOCMGET reports initial DTR|RTS + hardware CTS|DSR");

    pthread_mutex_lock(&esp_dev->mu);
    size_t ctrl_before = esp_dev->num_ctrls;
    pthread_mutex_unlock(&esp_dev->mu);

    uint32_t set_rts_only = VTTY_TIOCM_RTS; /* Atomic DTR=0, RTS=1 (esptool UnixTightReset) */
    check(vtty_test_ctl_rpc(vtty_dir, VTTY_KIND_ACM, 0, 0x2001ULL, VTTY_TIOCMSET, 0,
                            &set_rts_only, 4U, NULL, 0, NULL) == 0, "TIOCMSET atomic DTR=0 RTS=1");
    pthread_mutex_lock(&esp_dev->mu);
    check(esp_dev->num_ctrls == ctrl_before + 1U &&
          esp_dev->ctrls[ctrl_before].req == 0x22U &&
          esp_dev->ctrls[ctrl_before].val == 0x0002U,
          "TIOCMSET sent single atomic USB control transfer (DTR=0, RTS=1)");
    pthread_mutex_unlock(&esp_dev->mu);

    uint32_t bis_dtr = VTTY_TIOCM_DTR;
    check(vtty_test_ctl_rpc(vtty_dir, VTTY_KIND_ACM, 0, 0x2001ULL, VTTY_TIOCMBIS, 0,
                            &bis_dtr, 4U, NULL, 0, NULL) == 0, "TIOCMBIS DTR");
    uint32_t bic_rts = VTTY_TIOCM_RTS;
    check(vtty_test_ctl_rpc(vtty_dir, VTTY_KIND_ACM, 0, 0x2001ULL, VTTY_TIOCMBIC, 0,
                            &bic_rts, 4U, NULL, 0, NULL) == 0, "TIOCMBIC RTS");
    check(vtty_test_ctl_rpc(vtty_dir, VTTY_KIND_ACM, 0, 0x2001ULL, VTTY_TIOCMGET, 0,
                            NULL, 0, &mbits, 4U, &olen) == 0 &&
          (mbits & (VTTY_TIOCM_DTR | VTTY_TIOCM_RTS)) == (int32_t)VTTY_TIOCM_DTR,
          "TIOCMBIS/TIOCMBIC left DTR=1 RTS=0");

    /* 4d. TIOCOUTQ + Async TCSBRK(1) TX drain */
    pthread_mutex_lock(&esp_dev->mu);
    esp_dev->hold_tx = true;
    pthread_mutex_unlock(&esp_dev->mu);

    uint8_t bulk_tx[1024];
    memset(bulk_tx, 0x55, sizeof(bulk_tx));
    check(send(acm_fd, bulk_tx, sizeof(bulk_tx), MSG_NOSIGNAL) == (ssize_t)sizeof(bulk_tx),
          "send 1024B while TX URB held");

    int32_t outq = -1;
    check(vtty_test_ctl_rpc(vtty_dir, VTTY_KIND_ACM, 0, 0x2001ULL, VTTY_TIOCOUTQ, 0,
                            NULL, 0, &outq, 4U, &olen) == 0 && outq == 1024,
          "TIOCOUTQ reports exact 1024 in-flight bytes");

    struct async_rpc_arg drain_arg;
    memset(&drain_arg, 0, sizeof(drain_arg));
    drain_arg.vtty_dir = vtty_dir;
    drain_arg.kind = VTTY_KIND_ACM;
    drain_arg.port_idx = 0;
    drain_arg.cookie = 0x2001ULL;
    drain_arg.cmd = VTTY_TCSBRK;
    drain_arg.raw_arg = 1ULL; /* tcdrain */
    pthread_t drain_th;
    check(pthread_create(&drain_th, NULL, async_rpc_thread, &drain_arg) == 0, "start TCSBRK(1) thread");
    sleep_ms(50U);
    check(drain_arg.done == 0, "TCSBRK(1) waits while TX URB is still in flight");

    mock_dev_release_held_tx(esp_dev);
    pthread_join(drain_th, NULL);
    check(drain_arg.done == 1 && drain_arg.ret == 0, "TCSBRK(1) returns 0 once TX URB completes");

    check(vtty_test_ctl_rpc(vtty_dir, VTTY_KIND_ACM, 0, 0x2001ULL, VTTY_TIOCOUTQ, 0,
                            NULL, 0, &outq, 4U, &olen) == 0 && outq == 0,
          "TIOCOUTQ is 0 after TX drain");

    /* 4e. TCFLSH & TIOCSBRK / TIOCCBRK */
    pthread_mutex_lock(&ftdi_dev->mu);
    size_t ftdi_c0 = ftdi_dev->num_ctrls;
    pthread_mutex_unlock(&ftdi_dev->mu);
    check(vtty_test_ctl_rpc(vtty_dir, VTTY_KIND_USB, 0, 0x3001ULL, VTTY_TCFLSH, VTTY_TCIOFLUSH,
                            NULL, 0, NULL, 0, NULL) == 0, "TCFLSH(TCIOFLUSH) on FTDI succeeds");
    pthread_mutex_lock(&ftdi_dev->mu);
    check(ftdi_dev->num_ctrls >= ftdi_c0 + 2U &&
          ftdi_dev->ctrls[ftdi_c0].val == 0x0001U &&
          ftdi_dev->ctrls[ftdi_c0 + 1U].val == 0x0002U,
          "FTDI TCIOFLUSH issued both RX(1) and TX(2) USB purges");
    pthread_mutex_unlock(&ftdi_dev->mu);

    check(vtty_test_ctl_rpc(vtty_dir, VTTY_KIND_ACM, 0, 0x2001ULL, VTTY_TIOCSBRK, 0,
                            NULL, 0, NULL, 0, NULL) == 0, "TIOCSBRK succeeds");
    check(vtty_test_ctl_rpc(vtty_dir, VTTY_KIND_ACM, 0, 0x2001ULL, VTTY_TIOCCBRK, 0,
                            NULL, 0, NULL, 0, NULL) == 0, "TIOCCBRK succeeds");

    /* 4f. TIOCEXCL / TIOCNXCL */
    check(vtty_test_ctl_rpc(vtty_dir, VTTY_KIND_ACM, 0, 0x2001ULL, VTTY_TIOCEXCL, 0,
                            NULL, 0, NULL, 0, NULL) == 0, "TIOCEXCL succeeds");
    int blocked_fd = vtty_test_open_data(vtty_dir, 'a', 0, 'w', 0x2002ULL, &ack);
    check(blocked_fd < 0 && ack.magic == VTTY_MAGIC && ack.err == -EBUSY,
          "open rejected with -EBUSY while TIOCEXCL active");
    check(vtty_test_ctl_rpc(vtty_dir, VTTY_KIND_ACM, 0, 0x2001ULL, VTTY_TIOCNXCL, 0,
                            NULL, 0, NULL, 0, NULL) == 0, "TIOCNXCL succeeds");
    int acm_fd2 = vtty_test_open_data(vtty_dir, 'a', 0, 'w', 0x2002ULL, &ack);
    check(acm_fd2 >= 0 && ack.err == 0, "open succeeds after TIOCNXCL");

    /* 4g. VTTY_CMD_FLOCK: re-entry, non-blocking conflict, blocking wake on unlock & close */
    check(vtty_test_ctl_rpc(vtty_dir, VTTY_KIND_ACM, 0, 0x2001ULL, VTTY_CMD_FLOCK,
                            VTTY_LOCK_EX | VTTY_LOCK_NB, NULL, 0, NULL, 0, NULL) == 0,
          "client 1 acquires LOCK_EX|LOCK_NB");
    check(vtty_test_ctl_rpc(vtty_dir, VTTY_KIND_ACM, 0, 0x2001ULL, VTTY_CMD_FLOCK,
                            VTTY_LOCK_EX | VTTY_LOCK_NB, NULL, 0, NULL, 0, NULL) == 0,
          "client 1 re-entrant LOCK_EX is idempotent");
    check(vtty_test_ctl_rpc(vtty_dir, VTTY_KIND_ACM, 0, 0x2002ULL, VTTY_CMD_FLOCK,
                            VTTY_LOCK_EX | VTTY_LOCK_NB, NULL, 0, NULL, 0, NULL) == -EWOULDBLOCK,
          "client 2 LOCK_EX|LOCK_NB conflicts with -EWOULDBLOCK");
    check(vtty_test_ctl_rpc(vtty_dir, VTTY_KIND_ACM, 0, 0x2002ULL, VTTY_CMD_FLOCK,
                            VTTY_LOCK_SH | VTTY_LOCK_NB, NULL, 0, NULL, 0, NULL) == -EWOULDBLOCK,
          "client 2 LOCK_SH|LOCK_NB conflicts with -EWOULDBLOCK");

    /* Blocking LOCK_EX wakes on LOCK_UN */
    struct async_rpc_arg flk_arg;
    memset(&flk_arg, 0, sizeof(flk_arg));
    flk_arg.vtty_dir = vtty_dir;
    flk_arg.kind = VTTY_KIND_ACM;
    flk_arg.port_idx = 0;
    flk_arg.cookie = 0x2002ULL;
    flk_arg.cmd = VTTY_CMD_FLOCK;
    flk_arg.raw_arg = VTTY_LOCK_EX;
    pthread_t flk_th;
    check(pthread_create(&flk_th, NULL, async_rpc_thread, &flk_arg) == 0, "start blocking flock");
    sleep_ms(40U);
    check(flk_arg.done == 0, "blocking LOCK_EX waits while client 1 holds lock");
    check(vtty_test_ctl_rpc(vtty_dir, VTTY_KIND_ACM, 0, 0x2001ULL, VTTY_CMD_FLOCK,
                            VTTY_LOCK_UN, NULL, 0, NULL, 0, NULL) == 0, "client 1 LOCK_UN");
    pthread_join(flk_th, NULL);
    check(flk_arg.done == 1 && flk_arg.ret == 0, "client 2 acquired LOCK_EX immediately after LOCK_UN");

    /* Client 2 now holds LOCK_EX; close client 2 data socket -> auto-releases lock for client 1! */
    memset(&flk_arg, 0, sizeof(flk_arg));
    flk_arg.vtty_dir = vtty_dir;
    flk_arg.kind = VTTY_KIND_ACM;
    flk_arg.port_idx = 0;
    flk_arg.cookie = 0x2001ULL;
    flk_arg.cmd = VTTY_CMD_FLOCK;
    flk_arg.raw_arg = VTTY_LOCK_EX;
    check(pthread_create(&flk_th, NULL, async_rpc_thread, &flk_arg) == 0, "start blocking flock on close");
    sleep_ms(40U);
    check(flk_arg.done == 0, "client 1 waiting on client 2 flock");
    close(acm_fd2);
    pthread_join(flk_th, NULL);
    check(flk_arg.done == 1 && flk_arg.ret == 0, "closing client 2 data socket auto-released flock");

    /* --- 5. Hotplug Unplug (POLLHUP) + 10s Grace Reservation + Slot Reuse via usb.sock uevent --- */
    remove_sysfs_usb_device(sys_root, 1, 2);
    mock_uevent_push(&usrv, "remove@/devices/virtual/usb/1-2");

    struct pollfd hpfd = { acm_fd, POLLIN, 0 };
    check(poll(&hpfd, 1, 1000) == 1, "unplug wakes open client socket");
    uint8_t eof_b;
    ssize_t eof_n = recv(acm_fd, &eof_b, 1, MSG_DONTWAIT);
    check(eof_n == 0 || (hpfd.revents & POLLHUP) != 0, "unplug delivers POLLHUP/EOF to open client");
    close(acm_fd);

    check(vtty_join3(p, sizeof(p), vtty_dir, "dev", "ttyACM0") == 0 && access(p, F_OK) != 0,
          "dev/ttyACM0 unlinked on unplug");
    check(vtty_join3(p, sizeof(p), vtty_dir, "sys-class-tty", "ttyACM0") == 0 && access(p, F_OK) != 0,
          "sys-class-tty/ttyACM0 removed on unplug");
    check(vtty_test_ctl_rpc(vtty_dir, VTTY_KIND_ACM, 0, 0x2001ULL, VTTY_TCGETS, 0,
                            NULL, 0, &t1, sizeof(t1), &olen) == -ENODEV,
          "ctl RPC after unplug returns -ENODEV");

    /* Plug in unrelated Arduino (1-7) during 10s grace window -> must get ttyACM1, NOT ttyACM0! */
    add_sysfs_usb_device(sys_root, 1, 7, &ard_desc, "2341\n", "0043\n",
                         "ARD-1\n", "Arduino\n", "Uno\n", 0);
    mock_uevent_push(&usrv, "add@/devices/virtual/usb/1-7");

    bool ard_appeared = false;
    check(vtty_join3(p, sizeof(p), vtty_dir, "dev", "ttyACM1") == 0, "j");
    for (int t = 0; t < 100; t++) {
        if (access(p, F_OK) == 0) { ard_appeared = true; break; }
        sleep_ms(10U);
    }
    check(ard_appeared, "unrelated Arduino assigned ttyACM1 (respects ttyACM0 10s grace reservation)");
    check(vtty_join3(p, sizeof(p), vtty_dir, "dev", "ttyACM0") == 0 && access(p, F_OK) != 0,
          "ttyACM0 still reserved");

    /* Replug ESP32-S3 at NEW devnum 1-9 -> must REUSE ttyACM0! */
    add_sysfs_usb_device(sys_root, 1, 9, &esp_desc, "303a\n", "1001\n",
                         "ESPS3-001\n", "Espressif\n", "USB JTAG/serial debug unit\n", 0);
    mock_uevent_push(&usrv, "add@/devices/virtual/usb/1-9");

    bool esp_reused = false;
    check(vtty_join3(p, sizeof(p), vtty_dir, "dev", "ttyACM0") == 0, "j");
    for (int t = 0; t < 100; t++) {
        if (access(p, F_OK) == 0) { esp_reused = true; break; }
        sleep_ms(10U);
    }
    check(esp_reused, "ESP32-S3 bootloader re-enumeration reused ttyACM0");
    check(vtty_join3(p, sizeof(p), vtty_dir, "sys-class-tty", "ttyACM0/device") == 0 &&
          realpath(p, real_buf) != NULL, "reused ttyACM0/device resolves");
    check(vtty_join2(exp_if, sizeof(exp_if), virt_usb, "1-9/1-9:1.0") == 0 &&
          strcmp(real_buf, exp_if) == 0, "reused ttyACM0 points to new devnum 1-9/1-9:1.0");
    {
        struct stat st;
        check(vtty_join3(p, sizeof(p), vtty_dir, "dev-view", "ttyACM0") == 0 &&
              lstat(p, &st) == 0, "dev-view/ttyACM0 restored on replug");
        check(vtty_join3(p, sizeof(p), vtty_dir, "dev-view", "ttyACM1") == 0 &&
              lstat(p, &st) == 0, "dev-view/ttyACM1 present");
    }

    /* Unplug ALL remaining devices -> dev-view MUST be removed when active count hits 0 */
    close(ftdi_fd);
    remove_sysfs_usb_device(sys_root, 1, 4);
    remove_sysfs_usb_device(sys_root, 1, 5);
    remove_sysfs_usb_device(sys_root, 1, 7);
    remove_sysfs_usb_device(sys_root, 1, 9);
    mock_uevent_push(&usrv, "remove@/devices/virtual/usb/1-9");

    bool dev_view_removed = false;
    check(vtty_join2(p, sizeof(p), vtty_dir, "dev-view") == 0, "j");
    for (int t = 0; t < 100; t++) {
        struct stat st;
        if (lstat(p, &st) != 0 && errno == ENOENT) {
            dev_view_removed = true;
            break;
        }
        sleep_ms(10U);
    }
    check(dev_view_removed, "dev-view removed completely when active port count drops to 0");

    /* Replug Arduino (1-7) -> dev-view recreated atomically with snapshot + ttyACM1 */
    add_sysfs_usb_device(sys_root, 1, 7, &ard_desc, "2341\n", "0043\n",
                         "ARD-1\n", "Arduino\n", "Uno\n", 0);
    mock_uevent_push(&usrv, "add@/devices/virtual/usb/1-7");

    bool recreated = false;
    check(vtty_join3(p, sizeof(p), vtty_dir, "dev-view", "ttyACM1") == 0, "j");
    for (int t = 0; t < 100; t++) {
        struct stat st;
        if (lstat(p, &st) == 0) {
            recreated = true;
            break;
        }
        sleep_ms(10U);
    }
    check(recreated, "dev-view recreated atomically on 0 -> 1 transition");
    {
        struct stat st;
        check(vtty_join3(p, sizeof(p), vtty_dir, "dev-view", "dri") == 0 &&
              lstat(p, &st) == 0 && S_ISDIR(st.st_mode), "recreated dev-view still has /dev/dri");
    }

    /* Shutdown daemon & verify clean exit + cleanup */
    stop_daemon = 1;
    mock_uevent_push(&usrv, "change@/devices/virtual/usb/1-7");
    pthread_join(daemon_th, NULL);
    check(darg.rc == 0, "vtty daemon stopped cleanly with rc=0");

    usrv.stop = 1;
    shutdown(usrv.listen_fd, SHUT_RDWR);
    pthread_join(uevent_th, NULL);
    close(usrv.listen_fd);
    if (usrv.sub_fd >= 0) close(usrv.sub_fd);
    pthread_mutex_destroy(&usrv.mu);
    for (size_t i = 0U; i < bctx.num_devs; i++) pthread_mutex_destroy(&bctx.devs[i].mu);
    pthread_mutex_destroy(&bctx.mu);

    /* --- 6. Verify default Contract B symlink target (/sys/devices/virtual/usb/...) --- */
    stop_daemon = 0;
    ready_daemon = 0;
    memset(&darg, 0, sizeof(darg));
    darg.opts.vtty_dir = vtty_dir;
    darg.opts.usb_sock_path = "";
    darg.opts.sys_usb_dir = sys_usb;
    darg.opts.sys_usb_link_base = NULL; /* Contract B default! */
    darg.opts.dev_root = dev_root;
    darg.opts.rescan_ms = 50ULL;
    darg.opts.backend = &be;
    darg.opts.ext_stop = &stop_daemon;
    darg.opts.ready_flag = &ready_daemon;
    check(pthread_create(&daemon_th, NULL, daemon_runner_thread, &darg) == 0, "start default-base daemon");
    for (int t = 0; t < 200 && !ready_daemon; t++) sleep_ms(10U);
    check(ready_daemon == 1, "default-base daemon ready");

    check(vtty_join3(p, sizeof(p), vtty_dir, "sys-class-tty", "ttyACM0/device") == 0, "j");
    rl = readlink(p, link_buf, sizeof(link_buf) - 1U);
    check(rl > 0, "readlink default Contract B device symlink");
    link_buf[rl] = '\0';
    check(strcmp(link_buf, "/sys/devices/virtual/usb/1-7/1-7:1.0") == 0,
          "default Contract B device symlink targets /sys/devices/virtual/usb/<bus>-<dev>/<bus>-<dev>:<cfg>.<ifnum>");

    stop_daemon = 1;
    pthread_join(daemon_th, NULL);
    check(darg.rc == 0, "default-base daemon exited cleanly");

    vtty_remove_tree_children(tmp_root);
    (void)rmdir(tmp_root);
}

/* -------------------------------------------------------------------------
 * Test 6: Conditional dev-view (0 ports absent) + SELinux EACCES Probe Fallback
 * ------------------------------------------------------------------------- */

static void test_dev_view_zero_and_selinux_fallback(void) {
    char tmp_root[] = "/tmp/oronix-vtty-dv-XXXXXX";
    check(mkdtemp(tmp_root) != NULL, "mkdtemp dv");

    char vtty_dir[PATH_MAX], sys_root[PATH_MAX], sys_usb[PATH_MAX], virt_usb[PATH_MAX];
    char dev_root[PATH_MAX], usb_sock[PATH_MAX], p[PATH_MAX];
    check(vtty_join2(vtty_dir, sizeof(vtty_dir), tmp_root, "vtty") == 0, "j");
    check(vtty_join2(sys_root, sizeof(sys_root), tmp_root, "sys") == 0, "j");
    check(vtty_join2(sys_usb, sizeof(sys_usb), sys_root, "bus/usb/devices") == 0, "j");
    check(vtty_join2(virt_usb, sizeof(virt_usb), sys_root, "devices/virtual/usb") == 0, "j");
    check(vtty_join2(dev_root, sizeof(dev_root), tmp_root, "dev_root") == 0, "j");
    check(vtty_join2(usb_sock, sizeof(usb_sock), tmp_root, "usb.sock") == 0, "j");

    check(vtty_mkdir_p(vtty_dir, 0755) == 0, "m");
    check(vtty_mkdir_p(sys_root, 0755) == 0, "m");
    check(vtty_join2(p, sizeof(p), sys_root, "devices") == 0 && vtty_mkdir_p(p, 0755) == 0, "m");
    check(vtty_join2(p, sizeof(p), sys_root, "devices/virtual") == 0 && vtty_mkdir_p(p, 0755) == 0, "m");
    check(vtty_mkdir_p(virt_usb, 0755) == 0, "m");
    check(vtty_join2(p, sizeof(p), sys_root, "bus") == 0 && vtty_mkdir_p(p, 0755) == 0, "m");
    check(vtty_join2(p, sizeof(p), sys_root, "bus/usb") == 0 && vtty_mkdir_p(p, 0755) == 0, "m");
    check(vtty_mkdir_p(sys_usb, 0755) == 0, "m");

    /* Populate dev_root and remove read permission (0111) to simulate SELinux EACCES on opendir("/dev") */
    check(vtty_mkdir_p(dev_root, 0755) == 0, "mkdir dev_root");
    check(vtty_join2(p, sizeof(p), dev_root, "input") == 0 && vtty_mkdir_p(p, 0755) == 0, "m");
    check(vtty_join2(p, sizeof(p), dev_root, "bus") == 0 && vtty_mkdir_p(p, 0755) == 0, "m");
    check(vtty_join2(p, sizeof(p), dev_root, "hidraw3") == 0, "j"); write_file_str(p, "");
    check(vtty_join2(p, sizeof(p), dev_root, "unlisted_node") == 0, "j"); write_file_str(p, "");

    bool enforced_eacces = false;
    if (geteuid() != 0) {
        check(chmod(dev_root, 0111) == 0, "chmod 0111 dev_root");
        DIR *probe_d = opendir(dev_root);
        if (!probe_d && errno == EACCES) {
            enforced_eacces = true;
        } else if (probe_d) {
            closedir(probe_d);
        }
    }

    struct mock_uevent_srv usrv;
    memset(&usrv, 0, sizeof(usrv));
    usrv.sub_fd = -1;
    pthread_mutex_init(&usrv.mu, NULL);
    usrv.listen_fd = vtty_bind_unix_socket(usb_sock, SOCK_SEQPACKET);
    check(usrv.listen_fd >= 0, "bind mock usb.sock");
    pthread_t uevent_th;
    check(pthread_create(&uevent_th, NULL, mock_uevent_thread, &usrv) == 0, "start uevent");

    struct mock_vtty_backend_ctx bctx;
    memset(&bctx, 0, sizeof(bctx));
    pthread_mutex_init(&bctx.mu, NULL);
    struct vtty_usb_backend be;
    memset(&be, 0, sizeof(be));
    be.ctx = &bctx;
    be.open_dev = mock_be_open;
    be.close_dev = mock_be_close;
    be.fill_transport = mock_be_fill_transport;
    be.submit_rx = mock_be_submit_rx;
    be.submit_tx = mock_be_submit_tx;
    be.discard_all = mock_be_discard_all;
    be.reap_urb = mock_be_reap_urb;

    volatile int stop_daemon = 0;
    volatile int ready_daemon = 0;
    struct daemon_thread_arg darg;
    memset(&darg, 0, sizeof(darg));
    darg.opts.vtty_dir = vtty_dir;
    darg.opts.usb_sock_path = usb_sock;
    darg.opts.sys_usb_dir = sys_usb;
    darg.opts.sys_usb_link_base = virt_usb;
    darg.opts.dev_root = dev_root;
    darg.opts.rescan_ms = 50ULL;
    darg.opts.backend = &be;
    darg.opts.ext_stop = &stop_daemon;
    darg.opts.ready_flag = &ready_daemon;

    pthread_t daemon_th;
    check(pthread_create(&daemon_th, NULL, daemon_runner_thread, &darg) == 0, "start dv daemon");
    for (int t = 0; t < 200 && !ready_daemon; t++) sleep_ms(10U);
    check(ready_daemon == 1, "dv daemon ready");

    /* With 0 devices, dev-view must NOT exist */
    struct stat st;
    check(vtty_join2(p, sizeof(p), vtty_dir, "dev-view") == 0 &&
          lstat(p, &st) != 0 && errno == ENOENT,
          "0 devices: dev-view absent at startup");

    /* Plug in 1 Arduino -> dev-view appears with probed input, bus, hidraw3 + baseline + ttyACM0 */
    struct desc_builder ard_desc;
    build_arduino_cdc_desc(&ard_desc);
    add_sysfs_usb_device(sys_root, 1, 2, &ard_desc, "2341\n", "0043\n",
                         "ARD-SE\n", "Arduino\n", "Uno\n", 0);
    mock_uevent_push(&usrv, "add@/devices/virtual/usb/1-2");

    bool appeared = false;
    check(vtty_join3(p, sizeof(p), vtty_dir, "dev-view", "ttyACM0") == 0, "j");
    for (int t = 0; t < 100; t++) {
        if (lstat(p, &st) == 0) { appeared = true; break; }
        sleep_ms(10U);
    }
    check(appeared, "1 device: dev-view created with ttyACM0");
    check(vtty_join3(p, sizeof(p), vtty_dir, "dev-view", "input") == 0 &&
          lstat(p, &st) == 0 && S_ISDIR(st.st_mode), "SELinux fallback probed /dev/input");
    check(vtty_join3(p, sizeof(p), vtty_dir, "dev-view", "bus") == 0 &&
          lstat(p, &st) == 0 && S_ISDIR(st.st_mode), "SELinux fallback probed /dev/bus");
    check(vtty_join3(p, sizeof(p), vtty_dir, "dev-view", "hidraw3") == 0 &&
          lstat(p, &st) == 0 && S_ISREG(st.st_mode), "SELinux fallback probed /dev/hidraw3");
    check(vtty_join3(p, sizeof(p), vtty_dir, "dev-view", "null") == 0 &&
          lstat(p, &st) == 0, "SELinux fallback populated baseline /dev/null");
    if (enforced_eacces) {
        check(vtty_join3(p, sizeof(p), vtty_dir, "dev-view", "unlisted_node") == 0 &&
              lstat(p, &st) != 0 && errno == ENOENT,
              "opendir(0111) failed with EACCES as expected while probes succeeded");
    }

    /* Unplug Arduino -> dev-view removed again */
    remove_sysfs_usb_device(sys_root, 1, 2);
    mock_uevent_push(&usrv, "remove@/devices/virtual/usb/1-2");
    bool gone = false;
    check(vtty_join2(p, sizeof(p), vtty_dir, "dev-view") == 0, "j");
    for (int t = 0; t < 100; t++) {
        if (lstat(p, &st) != 0 && errno == ENOENT) { gone = true; break; }
        sleep_ms(10U);
    }
    check(gone, "1 -> 0 unplug removes dev-view");

    stop_daemon = 1;
    mock_uevent_push(&usrv, "change@/devices/virtual/usb/1-2");
    pthread_join(daemon_th, NULL);
    check(darg.rc == 0, "dv daemon exited cleanly");

    usrv.stop = 1;
    shutdown(usrv.listen_fd, SHUT_RDWR);
    pthread_join(uevent_th, NULL);
    close(usrv.listen_fd);
    if (usrv.sub_fd >= 0) close(usrv.sub_fd);
    pthread_mutex_destroy(&usrv.mu);
    pthread_mutex_destroy(&bctx.mu);

    (void)chmod(dev_root, 0755);
    vtty_remove_tree_children(tmp_root);
    (void)rmdir(tmp_root);
}

/* -------------------------------------------------------------------------
 * Test 7: Real-Deadline Idle poll() Sleep (Eliminate 20 Hz Timer Wakeups)
 * ------------------------------------------------------------------------- */

static long read_proc_voluntary_ctxt_switches(pid_t pid) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/%ld/status", (long)pid);
    FILE *fp = fopen(path, "r");
    if (!fp) return -1L;
    char line[256];
    long val = -1L;
    while (fgets(line, sizeof(line), fp) != NULL) {
        if (strncmp(line, "voluntary_ctxt_switches:", 24U) == 0) {
            char *p = line + 24;
            while (*p == ' ' || *p == '\t') p++;
            val = strtol(p, NULL, 10);
            break;
        }
    }
    fclose(fp);
    return val;
}

static void test_idle_poll_sleep(void) {
    /* 7a. Direct unit verification of vtty_compute_poll_timeout_ms() */
    struct vtty_daemon fake;
    memset(&fake, 0, sizeof(fake));
    fake.uevent_fd = 10;
    fake.opts.usb_sock_path = "/run/usb.sock";
    fake.next_rescan_ms = 5000ULL;
    fake.next_uevent_retry_ms = 1200ULL; /* ignored when uevent_fd >= 0 */
    check(vtty_compute_poll_timeout_ms(&fake, 4000ULL) == 1000,
          "idle deadline returns exact 1000ms without 50ms clamp");

    fake.ports[0].state = SLOT_RESERVED;
    fake.ports[0].grace_until_ms = 4350ULL;
    check(vtty_compute_poll_timeout_ms(&fake, 4000ULL) == 350,
          "SLOT_RESERVED grace_until_ms narrows poll timeout");

    fake.num_ctls = 1U;
    fake.ctls[0].pend = PEND_BREAK;
    fake.ctls[0].deadline_ms = 4120ULL;
    check(vtty_compute_poll_timeout_ms(&fake, 4000ULL) == 120,
          "active PEND_BREAK deadline narrows poll timeout");

    fake.num_ctls = 0U;
    fake.ports[0].state = SLOT_FREE;
    fake.uevent_fd = -1;
    fake.next_uevent_retry_ms = 4420ULL;
    check(vtty_compute_poll_timeout_ms(&fake, 4000ULL) == 420,
          "disconnected uevent_fd considers next_uevent_retry_ms");

    fake.uevent_fd = 10;
    fake.next_rescan_ms = 200000ULL;
    check(vtty_compute_poll_timeout_ms(&fake, 4000ULL) == (int)VTTY_MAX_POLL_TIMEOUT_MS,
          "far-future deadline capped at VTTY_MAX_POLL_TIMEOUT_MS");
    check(vtty_compute_poll_timeout_ms(&fake, 200005ULL) == 0,
          "past deadline returns 0ms");

    /* 7b. Live idle wakeup test (in-process poll_wakeups + subprocess voluntary_ctxt_switches) */
    char tmp_root[] = "/tmp/oronix-vtty-idle-XXXXXX";
    check(mkdtemp(tmp_root) != NULL, "mkdtemp idle");

    char vtty_dir[PATH_MAX], empty_sys[PATH_MAX], usb_sock[PATH_MAX];
    check(vtty_join2(vtty_dir, sizeof(vtty_dir), tmp_root, "vtty") == 0, "j");
    check(vtty_join2(empty_sys, sizeof(empty_sys), tmp_root, "sys") == 0, "j");
    check(vtty_join2(usb_sock, sizeof(usb_sock), tmp_root, "usb.sock") == 0, "j");
    check(mkdir(vtty_dir, 0755) == 0 && mkdir(empty_sys, 0755) == 0, "mkdir idle dirs");

    struct mock_uevent_srv usrv;
    memset(&usrv, 0, sizeof(usrv));
    usrv.sub_fd = -1;
    pthread_mutex_init(&usrv.mu, NULL);
    usrv.listen_fd = vtty_bind_unix_socket(usb_sock, SOCK_SEQPACKET);
    check(usrv.listen_fd >= 0, "bind idle usb.sock");
    pthread_t uevent_th;
    check(pthread_create(&uevent_th, NULL, mock_uevent_thread, &usrv) == 0, "start idle uevent");

    /* In-process poll_wakeups verification */
    struct mock_vtty_backend_ctx bctx;
    memset(&bctx, 0, sizeof(bctx));
    pthread_mutex_init(&bctx.mu, NULL);
    struct vtty_usb_backend be;
    memset(&be, 0, sizeof(be));
    be.ctx = &bctx;
    be.open_dev = mock_be_open;
    be.close_dev = mock_be_close;
    be.fill_transport = mock_be_fill_transport;
    be.submit_rx = mock_be_submit_rx;
    be.submit_tx = mock_be_submit_tx;
    be.discard_all = mock_be_discard_all;
    be.reap_urb = mock_be_reap_urb;

    volatile int stop_daemon = 0;
    volatile int ready_daemon = 0;
    volatile uint64_t poll_wakeups = 0ULL;
    struct daemon_thread_arg darg;
    memset(&darg, 0, sizeof(darg));
    darg.opts.vtty_dir = vtty_dir;
    darg.opts.usb_sock_path = usb_sock;
    darg.opts.sys_usb_dir = empty_sys;
    darg.opts.backend = &be;
    darg.opts.ext_stop = &stop_daemon;
    darg.opts.ready_flag = &ready_daemon;
    darg.opts.poll_wakeups_out = &poll_wakeups;

    pthread_t daemon_th;
    check(pthread_create(&daemon_th, NULL, daemon_runner_thread, &darg) == 0, "start idle thread");
    for (int t = 0; t < 200 && !ready_daemon; t++) sleep_ms(10U);
    check(ready_daemon == 1, "idle daemon thread ready");
    sleep_ms(30U); /* allow first poll() entry */

    uint64_t w0 = poll_wakeups;
    sleep_ms(400U);
    uint64_t w1 = poll_wakeups;
    check((w1 - w0) <= 2ULL, "in-process idle poll wakeups over 400ms <= 2 (not 8-20)");

    stop_daemon = 1;
    mock_uevent_push(&usrv, "change@/devices/virtual/usb/idle-wake");
    pthread_join(daemon_th, NULL);
    check(darg.rc == 0, "idle daemon thread exited 0");

    /* Real subprocess voluntary_ctxt_switches verification via /proc/<pid>/status */
    pthread_mutex_lock(&usrv.mu);
    if (usrv.sub_fd >= 0) { close(usrv.sub_fd); usrv.sub_fd = -1; }
    pthread_mutex_unlock(&usrv.mu);

    pid_t pid = fork();
    check(pid >= 0, "fork idle subprocess");
    if (pid == 0) {
        char *av[] = {
            "oronix-usb-tools", "oronix-usb-serial",
            "--vtty-daemon", vtty_dir,
            "--sys-usb", empty_sys,
            "--usb-sock", usb_sock,
            NULL
        };
        execv("./oronix-usb-tools", av);
        _exit(127);
    }

    char ctl_p[PATH_MAX];
    check(vtty_join2(ctl_p, sizeof(ctl_p), vtty_dir, "ctl") == 0, "j");
    bool sub_ready = false;
    for (int t = 0; t < 200; t++) {
        pthread_mutex_lock(&usrv.mu);
        bool subscribed = (usrv.sub_fd >= 0);
        pthread_mutex_unlock(&usrv.mu);
        if (subscribed && access(ctl_p, F_OK) == 0) {
            sub_ready = true;
            break;
        }
        sleep_ms(10U);
    }
    check(sub_ready, "idle subprocess bound ctl and subscribed to uevent");
    sleep_ms(40U); /* settle into idle poll() */

    long sw0 = read_proc_voluntary_ctxt_switches(pid);
    sleep_ms(400U);
    long sw1 = read_proc_voluntary_ctxt_switches(pid);
    check(sw0 >= 0L && sw1 >= sw0, "read /proc/<pid>/status voluntary_ctxt_switches");
    check((sw1 - sw0) <= 5L, "idle subprocess voluntary_ctxt_switches over 400ms <= 5");

    /* SIGTERM must interrupt long poll() sleep promptly */
    uint64_t t_kill = vtty_now_ms();
    check(kill(pid, SIGTERM) == 0, "SIGTERM idle subprocess");
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    uint64_t t_exit = vtty_now_ms();
    check(WIFEXITED(st) && WEXITSTATUS(st) == 0, "idle subprocess exited 0 on SIGTERM");
    check((t_exit - t_kill) < 500ULL, "SIGTERM woke idle subprocess immediately");

    usrv.stop = 1;
    shutdown(usrv.listen_fd, SHUT_RDWR);
    pthread_join(uevent_th, NULL);
    close(usrv.listen_fd);
    if (usrv.sub_fd >= 0) close(usrv.sub_fd);
    pthread_mutex_destroy(&usrv.mu);
    pthread_mutex_destroy(&bctx.mu);

    vtty_remove_tree_children(tmp_root);
    (void)rmdir(tmp_root);
}

/* -------------------------------------------------------------------------
 * Test 8: Concurrent Daemon .lock Rejection & Inode-Safe Cleanup
 * ------------------------------------------------------------------------- */

static void test_lock_and_inode_safe_cleanup(void) {
    char tmp_root[] = "/tmp/oronix-vtty-lock-XXXXXX";
    check(mkdtemp(tmp_root) != NULL, "mkdtemp lock");

    char vtty_dir[PATH_MAX], vtty_dir2[PATH_MAX];
    char sys_root[PATH_MAX], sys_usb[PATH_MAX], virt_usb[PATH_MAX], dev_root[PATH_MAX], p[PATH_MAX];
    check(vtty_join2(vtty_dir, sizeof(vtty_dir), tmp_root, "vtty") == 0, "j");
    check(vtty_join2(vtty_dir2, sizeof(vtty_dir2), tmp_root, "vtty2") == 0, "j");
    check(vtty_join2(sys_root, sizeof(sys_root), tmp_root, "sys") == 0, "j");
    check(vtty_join2(sys_usb, sizeof(sys_usb), sys_root, "bus/usb/devices") == 0, "j");
    check(vtty_join2(virt_usb, sizeof(virt_usb), sys_root, "devices/virtual/usb") == 0, "j");
    check(vtty_join2(dev_root, sizeof(dev_root), tmp_root, "dev_root") == 0, "j");

    check(vtty_mkdir_p(vtty_dir, 0755) == 0, "m");
    check(vtty_mkdir_p(vtty_dir2, 0755) == 0, "m");
    check(vtty_mkdir_p(dev_root, 0755) == 0, "m");
    check(vtty_mkdir_p(sys_root, 0755) == 0, "m");
    check(vtty_join2(p, sizeof(p), sys_root, "devices") == 0 && vtty_mkdir_p(p, 0755) == 0, "m");
    check(vtty_join2(p, sizeof(p), sys_root, "devices/virtual") == 0 && vtty_mkdir_p(p, 0755) == 0, "m");
    check(vtty_mkdir_p(virt_usb, 0755) == 0, "m");
    check(vtty_join2(p, sizeof(p), sys_root, "bus") == 0 && vtty_mkdir_p(p, 0755) == 0, "m");
    check(vtty_join2(p, sizeof(p), sys_root, "bus/usb") == 0 && vtty_mkdir_p(p, 0755) == 0, "m");
    check(vtty_mkdir_p(sys_usb, 0755) == 0, "m");

    struct desc_builder ard_desc;
    build_arduino_cdc_desc(&ard_desc);
    add_sysfs_usb_device(sys_root, 1, 2, &ard_desc, "2341\n", "0043\n",
                         "ARD-LOCK\n", "Arduino\n", "Uno\n", 0);

    struct mock_vtty_backend_ctx bctx;
    memset(&bctx, 0, sizeof(bctx));
    pthread_mutex_init(&bctx.mu, NULL);
    (void)mock_backend_register(&bctx, 1, 2);

    struct vtty_usb_backend be;
    memset(&be, 0, sizeof(be));
    be.ctx = &bctx;
    be.open_dev = mock_be_open;
    be.close_dev = mock_be_close;
    be.fill_transport = mock_be_fill_transport;
    be.submit_rx = mock_be_submit_rx;
    be.submit_tx = mock_be_submit_tx;
    be.discard_all = mock_be_discard_all;
    be.reap_urb = mock_be_reap_urb;

    /* Start Daemon 1 on vtty_dir */
    volatile int stop1 = 0;
    volatile int ready1 = 0;
    struct daemon_thread_arg d1;
    memset(&d1, 0, sizeof(d1));
    d1.opts.vtty_dir = vtty_dir;
    d1.opts.usb_sock_path = "";
    d1.opts.sys_usb_dir = sys_usb;
    d1.opts.sys_usb_link_base = virt_usb;
    d1.opts.dev_root = dev_root;
    d1.opts.rescan_ms = 50ULL;
    d1.opts.backend = &be;
    d1.opts.ext_stop = &stop1;
    d1.opts.ready_flag = &ready1;

    pthread_t th1;
    check(pthread_create(&th1, NULL, daemon_runner_thread, &d1) == 0, "start daemon 1");
    for (int t = 0; t < 200 && !ready1; t++) sleep_ms(10U);
    check(ready1 == 1, "daemon 1 ready");

    char ctl_p[PATH_MAX], data_p[PATH_MAX], acm_p[PATH_MAX], dv_p[PATH_MAX];
    check(vtty_join2(ctl_p, sizeof(ctl_p), vtty_dir, "ctl") == 0, "j");
    check(vtty_join2(data_p, sizeof(data_p), vtty_dir, "data") == 0, "j");
    check(vtty_join3(acm_p, sizeof(acm_p), vtty_dir, "dev", "ttyACM0") == 0, "j");
    check(vtty_join2(dv_p, sizeof(dv_p), vtty_dir, "dev-view") == 0, "j");

    struct stat ctl_st1, data_st1, st;
    check(lstat(ctl_p, &ctl_st1) == 0 && lstat(data_p, &data_st1) == 0, "daemon 1 sockets exist");
    check(lstat(acm_p, &st) == 0 && lstat(dv_p, &st) == 0, "daemon 1 published ttyACM0 & dev-view");

    /* 8a. Second concurrent daemon (in-process) must fail -EBUSY without touching vtty_dir */
    struct vtty_daemon_opts d2_opts = d1.opts;
    d2_opts.ext_stop = NULL;
    d2_opts.ready_flag = NULL;
    int rc2 = run_vtty_daemon(&d2_opts);
    check(rc2 == -EBUSY, "concurrent daemon rejected with -EBUSY via .lock");

    /* Also verify concurrent CLI subprocess exits non-zero without disturbing daemon 1 */
    char *av_dup[] = {
        "oronix-usb-tools", "oronix-usb-serial",
        "--vtty-daemon", vtty_dir,
        "--sys-usb", sys_usb,
        "--usb-sock", "",
        NULL
    };
    struct subproc_res dup_res = run_exec("./oronix-usb-tools", av_dup);
    check(dup_res.exit_code == 1 && strstr(dup_res.err, "already running") != NULL,
          "concurrent CLI subprocess fails cleanly without touching vttyDir");

    /* Verify daemon 1 sockets and files remain intact & functional */
    struct stat ctl_st_chk, data_st_chk;
    check(lstat(ctl_p, &ctl_st_chk) == 0 &&
          ctl_st_chk.st_dev == ctl_st1.st_dev && ctl_st_chk.st_ino == ctl_st1.st_ino,
          "daemon 1 ctl inode untouched after rejected daemon 2");
    check(lstat(data_p, &data_st_chk) == 0 &&
          data_st_chk.st_dev == data_st1.st_dev && data_st_chk.st_ino == data_st1.st_ino,
          "daemon 1 data inode untouched after rejected daemon 2");
    check(lstat(acm_p, &st) == 0 && lstat(dv_p, &st) == 0,
          "daemon 1 dev/ttyACM0 & dev-view untouched after rejected daemon 2");

    struct vtty_open_ack ack;
    int cfd = vtty_test_open_data(vtty_dir, 'a', 0, 'w', 0x7777ULL, &ack);
    check(cfd >= 0 && ack.err == 0, "daemon 1 still accepts clients after rejected daemon 2");
    close(cfd);

    /* 8b. Simulate socket replacement by a newer daemon -> stale daemon 1 exit must NOT delete new sockets */
    int new_ctl_fd = vtty_bind_unix_socket(ctl_p, SOCK_SEQPACKET);
    int new_data_fd = vtty_bind_unix_socket(data_p, SOCK_STREAM);
    check(new_ctl_fd >= 0 && new_data_fd >= 0, "bind replacement ctl & data sockets");

    struct stat ctl_st2, data_st2;
    check(lstat(ctl_p, &ctl_st2) == 0 && lstat(data_p, &data_st2) == 0, "lstat replacement sockets");
    check(ctl_st2.st_ino != ctl_st1.st_ino || ctl_st2.st_dev != ctl_st1.st_dev,
          "replacement ctl has distinct inode");
    check(data_st2.st_ino != data_st1.st_ino || data_st2.st_dev != data_st1.st_dev,
          "replacement data has distinct inode");

    stop1 = 1;
    pthread_join(th1, NULL);
    check(d1.rc == 0, "stale daemon 1 exited cleanly");

    check(lstat(ctl_p, &ctl_st_chk) == 0 &&
          ctl_st_chk.st_dev == ctl_st2.st_dev && ctl_st_chk.st_ino == ctl_st2.st_ino,
          "stale daemon 1 did NOT unlink newer daemon's ctl socket");
    check(lstat(data_p, &data_st_chk) == 0 &&
          data_st_chk.st_dev == data_st2.st_dev && data_st_chk.st_ino == data_st2.st_ino,
          "stale daemon 1 did NOT unlink newer daemon's data socket");
    check(lstat(acm_p, &st) == 0 && lstat(dv_p, &st) == 0,
          "stale daemon 1 did NOT wipe subdirectories owned by newer daemon");

    close(new_ctl_fd);
    close(new_data_fd);

    /* 8c. Normal sole-owner shutdown removes matching sockets & subdirectories */
    volatile int stop3 = 0;
    volatile int ready3 = 0;
    struct daemon_thread_arg d3;
    memset(&d3, 0, sizeof(d3));
    d3.opts = d1.opts;
    d3.opts.vtty_dir = vtty_dir2;
    d3.opts.ext_stop = &stop3;
    d3.opts.ready_flag = &ready3;

    pthread_t th3;
    check(pthread_create(&th3, NULL, daemon_runner_thread, &d3) == 0, "start daemon 3");
    for (int t = 0; t < 200 && !ready3; t++) sleep_ms(10U);
    check(ready3 == 1, "daemon 3 ready");

    check(vtty_join2(ctl_p, sizeof(ctl_p), vtty_dir2, "ctl") == 0 && lstat(ctl_p, &st) == 0, "d3 ctl");
    check(vtty_join2(data_p, sizeof(data_p), vtty_dir2, "data") == 0 && lstat(data_p, &st) == 0, "d3 data");
    check(vtty_join2(dv_p, sizeof(dv_p), vtty_dir2, "dev-view") == 0 && lstat(dv_p, &st) == 0, "d3 dev-view");

    stop3 = 1;
    pthread_join(th3, NULL);
    check(d3.rc == 0, "daemon 3 exited cleanly");
    check(lstat(ctl_p, &st) != 0 && errno == ENOENT, "normal shutdown unlinks owned ctl");
    check(lstat(data_p, &st) != 0 && errno == ENOENT, "normal shutdown unlinks owned data");
    check(lstat(dv_p, &st) != 0 && errno == ENOENT, "normal shutdown removes dev-view");

    for (size_t i = 0U; i < bctx.num_devs; i++) pthread_mutex_destroy(&bctx.devs[i].mu);
    pthread_mutex_destroy(&bctx.mu);

    vtty_remove_tree_children(tmp_root);
    (void)rmdir(tmp_root);
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    test_multicall_and_sigterm();
    test_classification_and_peer_addr();
    test_live_vtty_daemon_e2e();
    test_dev_view_zero_and_selinux_fallback();
    test_idle_poll_sleep();
    test_lock_and_inode_safe_cleanup();
    printf("test_vtty_daemon PASSED (%d assertions)\n", g_passed);
    return 0;
}
